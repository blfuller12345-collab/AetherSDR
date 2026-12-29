#include "MemoryButtonsApplet.h"

#include "MemoryButtonStore.h"
#include "MemoryCommands.h"
#include "core/ThemeManager.h"
#include "models/RadioModel.h"
#include "models/SliceModel.h"

#include <QContextMenuEvent>
#include <QGridLayout>
#include <QInputDialog>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QResizeEvent>

namespace AetherSDR {

namespace {
constexpr int kButtonHeight = 46;
constexpr int kButtonMaxWidth = 150;
constexpr int kSpacing = 4;
constexpr int kMargin = 4;

const QString kButtonStyle = QStringLiteral(
    "QPushButton {"
    "  background: {{color.background.1}};"
    "  border: 1px solid {{color.background.2}};"
    "  border-radius: 3px;"
    "  color: {{color.text.primary}};"
    "  font-size: 11px;"
    "  font-weight: bold;"
    "  padding: 1px 2px;"
    "}"
    "QPushButton:hover { background: {{color.background.2}}; }"
    "QPushButton:checked {"
    "  background: {{color.accent.dim}};"
    "  border: 1px solid {{color.accent.bright}};"
    "}");
} // namespace

MemoryButtonsApplet::MemoryButtonsApplet(QWidget* parent)
    : QWidget(parent)
{
    theme::setContainer(this, QStringLiteral("applet/mem"));
    setAccessibleName(tr("Memory buttons"));
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

    m_grid = new QGridLayout(this);
    m_grid->setContentsMargins(kMargin, kMargin, kMargin, kMargin);
    m_grid->setSpacing(kSpacing);
    m_hint = new QLabel(this);
    m_hint->setWordWrap(true);
    m_hint->setAlignment(Qt::AlignCenter);
    ThemeManager::instance().applyStyleSheet(
        m_hint, QStringLiteral("QLabel { color: {{color.text.secondary}}; font-size: 11px; }"));
    for (int i = 0; i < MemoryButtonLayout::kMaxButtons; ++i) {
        auto* button = new QPushButton(this);
        button->setObjectName(QStringLiteral("memoryButton%1").arg(i + 1));
        button->setCheckable(true);
        button->setAutoDefault(false);
        // Space is the push-to-talk key: a clicked button must not take it.
        button->setFocusPolicy(Qt::NoFocus);
        button->setMinimumSize(40, kButtonHeight);
        button->setMaximumWidth(kButtonMaxWidth);
        button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        button->setContextMenuPolicy(Qt::CustomContextMenu);
        button->hide();
        ThemeManager::instance().applyStyleSheet(button, kButtonStyle);
        connect(button, &QPushButton::clicked, this, [this, i] {
            updateActive();   // the click toggled it; what is tuned decides
            if (i < m_shown.size()) { emit memoryActivated(m_shown[i].memory); }
        });
        connect(button, &QPushButton::customContextMenuRequested, this,
                [this, button, i](const QPoint& pos) { showMenu(i, button->mapToGlobal(pos)); });
        m_buttons.append(button);
    }
    // A radio reports its memories one at a time; draw them once.
    m_refreshTimer.setSingleShot(true);
    m_refreshTimer.setInterval(100);
    connect(&m_refreshTimer, &QTimer::timeout, this, &MemoryButtonsApplet::refresh);
    connect(&MemoryButtonStore::instance(), &MemoryButtonStore::changed,
            this, &MemoryButtonsApplet::refresh);
    refresh();
}

QSize MemoryButtonsApplet::sizeHint() const
{
    const int columns = qMax(1, m_columns);
    const int rows = qMax(1, int(m_shown.size() + columns - 1) / columns);
    return {240, 2 * kMargin + rows * kButtonHeight + (rows - 1) * kSpacing};
}

void MemoryButtonsApplet::setRadioModel(RadioModel* model)
{
    m_model = model;
    if (!model) { return; }
    const auto later = [this] { m_refreshTimer.start(); };
    connect(model, &RadioModel::memoryChanged, this, later);
    connect(model, &RadioModel::memoryRemoved, this, later);
    connect(model, &RadioModel::memoriesCleared, this, later);
    connect(model, &RadioModel::connectionStateChanged, this, later);
    refresh();
}

void MemoryButtonsApplet::setSlice(SliceModel* slice)
{
    if (m_slice == slice) { return; }
    if (m_slice) { m_slice->disconnect(this); }
    m_slice = slice;
    if (m_slice) {
        connect(m_slice, &SliceModel::frequencyChanged, this, &MemoryButtonsApplet::updateActive);
        connect(m_slice, &SliceModel::modeChanged, this, &MemoryButtonsApplet::updateActive);
        connect(m_slice, &SliceModel::repeaterOffsetDirChanged, this, &MemoryButtonsApplet::updateActive);
        connect(m_slice, &SliceModel::fmRepeaterOffsetFreqChanged, this, &MemoryButtonsApplet::updateActive);
        connect(m_slice, &SliceModel::fmToneModeChanged, this, &MemoryButtonsApplet::updateActive);
        connect(m_slice, &SliceModel::fmToneValueChanged, this, &MemoryButtonsApplet::updateActive);
    }
    updateActive();
}

void MemoryButtonsApplet::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    arrange();
}

void MemoryButtonsApplet::arrange()
{
    const int count = int(m_shown.size());
    const int columns = MemoryButtonLayout::columnsFor(width() - 2 * kMargin, count);
    if (columns == m_columns && count == m_arrangedCount) { return; }
    m_columns = columns;
    m_arrangedCount = count;
    m_grid->removeWidget(m_hint);
    for (QPushButton* button : m_buttons) { m_grid->removeWidget(button); }
    for (int column = 0; column <= MemoryButtonLayout::kMaxButtons; ++column) {
        m_grid->setColumnStretch(column, count > 0 && column < columns ? 1 : 0);
    }
    if (count == 0) {
        m_grid->addWidget(m_hint, 0, 0);
    }
    for (int i = 0; i < count; ++i) {
        m_grid->addWidget(m_buttons[i], i / columns, i % columns);
    }
    updateGeometry();
}

void MemoryButtonsApplet::refresh()
{
    const QString key = m_model ? MemoryButtonStore::keyFor(*m_model) : QString();
    m_shown.clear();
    if (!key.isEmpty()) {
        const auto list = MemoryButtonStore::instance().layout().buttons(key);
        for (int i = 0; i < list.size() && m_shown.size() < m_buttons.size(); ++i) {
            const int index = MemoryButtonLayout::resolve(list[i], m_model->memories());
            if (index < 0) { continue; }
            QPushButton* button = m_buttons[m_shown.size()];
            m_shown.append({i, index, button});
            const MemoryEntry memory = m_model->memories().value(index);
            const QString title = MemoryButtonLayout::title(list[i], memory);
            const QString frequency = MemoryButtonLayout::frequencyText(memory.freq);
            QString text = title.size() > 12 ? title.left(11) + QChar(0x2026) : title;
            text.replace(QLatin1Char('&'), QLatin1String("&&"));
            button->setText(QStringLiteral("%1\n%2\n%3").arg(text, frequency, memory.mode));
            button->setToolTip(tr("%1 · %2 MHz %3\nClick to recall. Right-click to move or change it.")
                                   .arg(QString(title).remove(QLatin1Char('<')), frequency, memory.mode));
            button->setAccessibleName(tr("Recall %1, %2 megahertz %3").arg(title, frequency, memory.mode));
        }
    }
    for (int i = 0; i < m_buttons.size(); ++i) { m_buttons[i]->setVisible(i < m_shown.size()); }
    m_hint->setText(key.isEmpty()
        ? tr("Memory buttons appear when a radio is connected.")
        : tr("Open Tools → Memory and tick Button beside the memories you want here."));
    m_hint->setVisible(m_shown.isEmpty());
    arrange();
    updateActive();
}

void MemoryButtonsApplet::updateActive()
{
    MemoryButtonLayout::Tuned tuned;
    if (m_slice) {
        const QString mode = m_slice->mode();
        tuned = {m_slice->frequency(), mode,
                 mode == QLatin1String("FM") || mode == QLatin1String("NFM"),
                 m_slice->repeaterOffsetDir(), m_slice->fmRepeaterOffsetFreq(),
                 m_slice->fmToneMode(), m_slice->fmToneValue().toDouble()};
    }
    for (const Shown& shown : m_shown) {
        bool on = false;
        if (m_model && m_slice) {
            const auto it = m_model->memories().constFind(shown.memory);
            on = it != m_model->memories().cend() && MemoryButtonLayout::isTuned(*it, tuned);
        }
        shown.button->setChecked(on);
    }
}

void MemoryButtonsApplet::contextMenuEvent(QContextMenuEvent* event)
{
    showMenu(-1, event->globalPos());
}

void MemoryButtonsApplet::showMenu(int shownIndex, const QPoint& globalPos)
{
    if (!m_model || MemoryButtonStore::keyFor(*m_model).isEmpty()) { return; }
    const QString key = MemoryButtonStore::keyFor(*m_model);
    const bool onButton = shownIndex >= 0 && shownIndex < m_shown.size();
    QMenu menu(this);
    QAction* left = nullptr;
    QAction* right = nullptr;
    QAction* rename = nullptr;
    QAction* remove = nullptr;
    if (onButton) {
        left = menu.addAction(tr("Move left"));
        left->setEnabled(shownIndex > 0);
        right = menu.addAction(tr("Move right"));
        right->setEnabled(shownIndex + 1 < m_shown.size());
        rename = menu.addAction(tr("Change the button's text…"));
        remove = menu.addAction(tr("Remove from the buttons"));
        remove->setToolTip(tr("The memory itself is kept."));
        menu.addSeparator();
    }
    QAction* save = menu.addAction(tr("Save what I'm tuned to as a button…"));
    save->setEnabled(m_slice != nullptr);
    QAction* window = menu.addAction(tr("Choose memories…"));

    const Shown target = onButton ? m_shown[shownIndex] : Shown{-1, -1, nullptr};
    const Shown before = onButton && shownIndex > 0 ? m_shown[shownIndex - 1] : target;
    const Shown after = onButton && shownIndex + 1 < m_shown.size() ? m_shown[shownIndex + 1] : target;
    const QPointer<MemoryButtonsApplet> guard(this);
    QAction* picked = menu.exec(globalPos);
    if (!guard || !picked || !m_model || MemoryButtonStore::keyFor(*m_model) != key) { return; }
    if (picked == window) { emit memoryWindowRequested(); return; }
    if (picked == save) { saveCurrent(); return; }
    if (picked == rename) { renameButton(shownIndex); return; }
    if (picked == remove) {
        MemoryButtonStore::instance().setButton(*m_model, target.memory, false);
        return;
    }
    const int other = picked == left ? before.position : after.position;
    auto list = MemoryButtonStore::instance().layout().buttons(key);
    if (target.position < list.size() && other < list.size()) {
        list.swapItemsAt(target.position, other);
        MemoryButtonStore::instance().setButtons(*m_model, list);
    }
}

void MemoryButtonsApplet::saveCurrent()
{
    if (!m_slice || !m_model) { return; }
    const QString key = MemoryButtonStore::keyFor(*m_model);
    const QPointer<MemoryButtonsApplet> guard(this);
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("Save memory"),
        tr("Name for %1 MHz %2:").arg(MemoryButtonLayout::frequencyText(m_slice->frequency()), m_slice->mode()),
        QLineEdit::Normal, {}, &ok).trimmed();
    if (!guard || !ok || name.isEmpty() || !m_slice || !m_model
        || MemoryButtonStore::keyFor(*m_model) != key) { return; }
    createMemoryFromSlice(m_model, m_slice, name, this,
        [this, key, name](int code, const QString& body, int index) {
        if (code != 0 || index < 0) {
            emit statusMessage(body.isEmpty() ? tr("Couldn't save the memory.") : body);
            return;
        }
        // The radio fills the new memory in after it accepts it.
        QTimer::singleShot(500, this, [this, key, name, index] {
            if (!m_model || MemoryButtonStore::keyFor(*m_model) != key) { return; }
            emit statusMessage(MemoryButtonStore::instance().setButton(*m_model, index, true)
                ? tr("Saved \"%1\" as a memory button.").arg(name)
                : tr("Saved \"%1\" to memories, but the buttons are full.").arg(name));
        });
    });
}

void MemoryButtonsApplet::renameButton(int shownIndex)
{
    if (!m_model || shownIndex >= m_shown.size()) { return; }
    const QString key = MemoryButtonStore::keyFor(*m_model);
    const int memory = m_shown[shownIndex].memory;
    const int position = m_shown[shownIndex].position;
    const QString old = MemoryButtonStore::instance().layout().buttons(key).value(position).label;
    const QPointer<MemoryButtonsApplet> guard(this);
    bool ok = false;
    const QString label = QInputDialog::getText(this, tr("Button text"),
        tr("Text for this button (leave empty for the memory's name):"),
        QLineEdit::Normal, old, &ok).trimmed();
    if (!guard || !ok || !m_model || MemoryButtonStore::keyFor(*m_model) != key) { return; }
    auto list = MemoryButtonStore::instance().layout().buttons(key);
    const int at = MemoryButtonStore::instance().layout().find(key, m_model->memories(), memory);
    if (at < 0) { return; }
    list[at].label = label;
    MemoryButtonStore::instance().setButtons(*m_model, list);
}

} // namespace AetherSDR
