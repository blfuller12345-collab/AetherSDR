#include "NightBlanker.h"

#include "core/AppSettings.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QEvent>
#include <QFormLayout>
#include <QLabel>
#include <QPalette>
#include <QSpinBox>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>

namespace AetherSDR {

namespace {
const QString kEnabledKey = QStringLiteral("NightBlankEnabled");
const QString kStartKey = QStringLiteral("NightBlankStartHour");
const QString kEndKey = QStringLiteral("NightBlankEndHour");
const QString kWakeKey = QStringLiteral("NightBlankWakeMinutes");
const QString kChangedKey = QStringLiteral("NightBlankChangedAtMs");
// Same zone SOS uses, so both blank on the same wall-clock hours.
const QByteArray kZoneId = QByteArrayLiteral("America/Chicago");
constexpr int kCheckIntervalMs = 15000;

QString hourLabel(int hour)
{
    const int h12 = hour % 12 == 0 ? 12 : hour % 12;
    return QStringLiteral("%1 %2").arg(h12).arg(hour < 12 ? QStringLiteral("AM") : QStringLiteral("PM"));
}

int clampedInt(const QString& key, int fallback, int lo, int hi)
{
    bool ok = false;
    const int v = AppSettings::instance().value(key, QString::number(fallback)).toString().toInt(&ok);
    return ok ? std::clamp(v, lo, hi) : fallback;
}

bool isWakeEvent(QEvent::Type type)
{
    switch (type) {
    case QEvent::MouseMove:
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonDblClick:
    case QEvent::KeyPress:
    case QEvent::Wheel:
    case QEvent::TouchBegin:
        return true;
    default:
        return false;
    }
}
} // namespace

NightBlankSchedule NightBlankSchedule::load()
{
    NightBlankSchedule s;
    auto& settings = AppSettings::instance();
    s.enabled = settings.value(kEnabledKey, "True").toString() == QLatin1String("True");
    s.startHour = clampedInt(kStartKey, 22, 0, 23);
    s.endHour = clampedInt(kEndKey, 5, 0, 23);
    s.wakeMinutes = clampedInt(kWakeKey, 30, 1, 240);
    s.changedAtMs = settings.value(kChangedKey, "0").toString().toLongLong();
    return s;
}

void NightBlankSchedule::save() const
{
    auto& settings = AppSettings::instance();
    settings.setValue(kEnabledKey, enabled ? "True" : "False");
    settings.setValue(kStartKey, QString::number(startHour));
    settings.setValue(kEndKey, QString::number(endHour));
    settings.setValue(kWakeKey, QString::number(wakeMinutes));
    settings.setValue(kChangedKey, QString::number(changedAtMs));
    settings.save();
}

QJsonObject NightBlankSchedule::toJson() const
{
    return QJsonObject{{"enabled", enabled},
                       {"startHour", startHour},
                       {"endHour", endHour},
                       {"wakeMinutes", wakeMinutes},
                       {"timeZone", QString::fromLatin1(kZoneId)},
                       {"changedAt", changedAtMs}};
}

QString NightBlankSchedule::label() const
{
    return hourLabel(startHour) + QStringLiteral(" - ") + hourLabel(endHour);
}

NightBlanker::NightBlanker(QWidget* window, TxActiveFn txActive)
    : QObject(window)
    , m_window(window)
    , m_txActive(std::move(txActive))
    , m_zone(kZoneId)
    , m_schedule(NightBlankSchedule::load())
{
    if (!m_zone.isValid()) { m_zone = QTimeZone::systemTimeZone(); }

    auto* overlay = new QWidget(m_window);
    overlay->setObjectName(QStringLiteral("nightBlankOverlay"));
    overlay->setAutoFillBackground(true);
    QPalette pal = overlay->palette();
    pal.setColor(QPalette::Window, Qt::black);
    overlay->setPalette(pal);
    overlay->setMouseTracking(true);
    overlay->setCursor(Qt::BlankCursor);
    overlay->hide();
    m_overlay = overlay;

    m_window->installEventFilter(this);
    qApp->installEventFilter(this);
    m_timer.setInterval(kCheckIntervalMs);
    connect(&m_timer, &QTimer::timeout, this, &NightBlanker::check);
    m_timer.start();
    QTimer::singleShot(0, this, &NightBlanker::check);
}

NightBlanker::~NightBlanker()
{
    qApp->removeEventFilter(this);
}

void NightBlanker::setSchedule(NightBlankSchedule schedule)
{
    schedule.changedAtMs = QDateTime::currentMSecsSinceEpoch();
    m_schedule = schedule;
    m_schedule.save();
    m_wokeUntilMs = 0;
    check();
    emit scheduleChanged(m_schedule);
}

void NightBlanker::editSchedule(QWidget* parent)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(tr("Night Blanking"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* intro = new QLabel(tr("Blacks out the AetherSDR window at night (Central time). "
                                "The radio and audio keep running. Moving the mouse or "
                                "pressing a key wakes it. SOS follows these times."), &dialog);
    intro->setWordWrap(true);
    layout->addWidget(intro);

    auto* form = new QFormLayout;
    auto* enabled = new QCheckBox(tr("Blank the window at night"), &dialog);
    enabled->setChecked(m_schedule.enabled);
    auto* start = new QComboBox(&dialog);
    auto* end = new QComboBox(&dialog);
    for (int h = 0; h < 24; ++h) {
        start->addItem(hourLabel(h), h);
        end->addItem(hourLabel(h), h);
    }
    start->setCurrentIndex(m_schedule.startHour);
    end->setCurrentIndex(m_schedule.endHour);
    auto* wake = new QSpinBox(&dialog);
    wake->setRange(1, 240);
    wake->setSuffix(tr(" minutes"));
    wake->setValue(m_schedule.wakeMinutes);
    form->addRow(enabled);
    form->addRow(tr("Go black at:"), start);
    form->addRow(tr("Come back at:"), end);
    form->addRow(tr("Stay awake after mouse/key:"), wake);
    layout->addLayout(form);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) { return; }
    NightBlankSchedule next;
    next.enabled = enabled->isChecked();
    next.startHour = start->currentData().toInt();
    next.endHour = end->currentData().toInt();
    next.wakeMinutes = wake->value();
    setSchedule(next);
}

bool NightBlanker::eventFilter(QObject* obj, QEvent* event)
{
    if (obj == m_window && event->type() == QEvent::Resize) {
        fitOverlay();
        return false;
    }
    if (!isWakeEvent(event->type())) { return false; }
    const bool wasBlanked = m_overlay && m_overlay->isVisible();
    wake();
    // The input that wakes the screen must not reach a control under the
    // black overlay (a stray click could key the radio).
    return wasBlanked && event->type() != QEvent::MouseMove;
}

bool NightBlanker::isNight() const
{
    if (!m_schedule.enabled || m_schedule.startHour == m_schedule.endHour) { return false; }
    const int hr = QDateTime::currentDateTime().toTimeZone(m_zone).time().hour();
    return m_schedule.startHour > m_schedule.endHour
        ? (hr >= m_schedule.startHour || hr < m_schedule.endHour)
        : (hr >= m_schedule.startHour && hr < m_schedule.endHour);
}

void NightBlanker::check()
{
    const bool txActive = m_txActive && m_txActive();
    setBlanked(!txActive && isNight() && QDateTime::currentMSecsSinceEpoch() > m_wokeUntilMs);
}

void NightBlanker::wake()
{
    if (!isNight()) {
        if (m_overlay && m_overlay->isVisible()) { setBlanked(false); }
        return;
    }
    m_wokeUntilMs = QDateTime::currentMSecsSinceEpoch() + qint64(m_schedule.wakeMinutes) * 60000;
    check();
}

void NightBlanker::setBlanked(bool blanked)
{
    if (!m_overlay || m_overlay->isVisible() == blanked) { return; }
    if (blanked) {
        fitOverlay();
        m_overlay->show();
        m_overlay->raise();
    } else {
        m_overlay->hide();
    }
}

void NightBlanker::fitOverlay()
{
    if (m_overlay && m_window) { m_overlay->setGeometry(m_window->rect()); }
}

} // namespace AetherSDR
