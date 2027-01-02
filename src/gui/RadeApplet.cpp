#ifdef HAVE_RADE_V2

#include "RadeApplet.h"
#include "core/ThemeManager.h"

#include <QAccessible>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>

#include <algorithm>

namespace {
// Base style for muted-grey informational labels (SNR value, offset, "SNR" caption).
// Signal-specific colors (#e0e040 / #00ff88) are substituted into this template
// by setRadeSnr; all other uses take the grey directly.
constexpr auto kMutedStyle =
    "QLabel { color: {{color.tile.muted|#8090a0}}; font-size: 10px;"
    " background: transparent; border: none; padding: 0; margin: 0; }";
} // namespace

namespace AetherSDR {

RadeApplet::RadeApplet(QWidget* parent)
    : QWidget(parent)
{
    theme::setContainer(this, QStringLiteral("applet/rade"));

    auto* vbox = new QVBoxLayout(this);
    vbox->setContentsMargins(4, 4, 4, 4);
    vbox->setSpacing(2);

    m_inactiveLabel = new QLabel(tr("RADE inactive"));
    ThemeManager::instance().applyStyleSheet(m_inactiveLabel,
        "QLabel { color: {{color.tile.off|#506070}}; font-size: 10px; "
        "background: transparent; border: none; }");
    m_inactiveLabel->setAlignment(Qt::AlignCenter);
    vbox->addWidget(m_inactiveLabel);

    m_dataRows = new QWidget;
    m_dataRows->setAttribute(Qt::WA_TranslucentBackground);
    auto* dataVbox = new QVBoxLayout(m_dataRows);
    dataVbox->setContentsMargins(0, 0, 0, 0);
    dataVbox->setSpacing(3);

    {
        auto* statusRow = new QHBoxLayout;
        statusRow->setContentsMargins(0, 0, 0, 0);
        statusRow->setSpacing(4);

        m_statusLabel = new QLabel;
        m_statusLabel->setTextFormat(Qt::RichText);
        ThemeManager::instance().applyStyleSheet(m_statusLabel,
            "QLabel { color: {{color.accent}}; font-size: 10px; font-weight: bold;"
            " background: transparent; border: none; padding: 0; margin: 0; }");

        m_tuneHintLabel = new QLabel;
        m_tuneHintLabel->setObjectName(QStringLiteral("radeAppletTuneHint"));
        // Fixed width keeps the status row steady as the hint appears and clears.
        m_tuneHintLabel->setFixedSize(14, 16);
        m_tuneHintLabel->setAlignment(Qt::AlignCenter);
        ThemeManager::instance().applyStyleSheet(m_tuneHintLabel,
            "QLabel { color: {{color.accent.warning}}; font-size: 11px; font-weight: bold;"
            " background: transparent; border: none; padding: 0; margin: 0; }");
        m_tuneHintLabel->hide();

        statusRow->addWidget(m_statusLabel);
        statusRow->addWidget(m_tuneHintLabel);
        statusRow->addStretch();
        dataVbox->addLayout(statusRow);
    }

    {
        auto* row = new QHBoxLayout;
        row->setContentsMargins(0, 0, 0, 0);
        row->setSpacing(4);

        auto* snrLbl = new QLabel(tr("SNR"));
        ThemeManager::instance().applyStyleSheet(snrLbl, kMutedStyle);

        m_snrLabel = new QLabel(QStringLiteral("---"));
        ThemeManager::instance().applyStyleSheet(m_snrLabel, kMutedStyle);

        row->addWidget(snrLbl);
        row->addWidget(m_snrLabel);
        row->addStretch();
        dataVbox->addLayout(row);
    }

    m_callsignLabel = new QLabel;
    ThemeManager::instance().applyStyleSheet(m_callsignLabel,
        "QLabel { color: {{color.accent}}; font-size: 10px; font-weight: bold;"
        " background: transparent; border: none; padding: 0; margin: 0; }");
    m_callsignLabel->hide();
    dataVbox->addWidget(m_callsignLabel);

    m_offsetLabel = new QLabel;
    ThemeManager::instance().applyStyleSheet(m_offsetLabel, kMutedStyle);
    m_offsetLabel->hide();
    dataVbox->addWidget(m_offsetLabel);

    m_heardByLabel = new QLabel;
    m_heardByLabel->setObjectName(QStringLiteral("radeHeardByLabel"));
    m_heardByLabel->setTextFormat(Qt::PlainText);
    m_heardByLabel->setWordWrap(true);
    m_heardByLabel->setToolTip(tr("Stations that decoded your last over, from FreeDV Reporter."));
    ThemeManager::instance().applyStyleSheet(m_heardByLabel,
        "QLabel { color: {{color.accent}}; font-size: 10px; font-weight: bold;"
        " background: transparent; border: none; padding: 0; margin: 0; }");
    m_heardByLabel->hide();
    dataVbox->addWidget(m_heardByLabel);

    m_autoTuneButton = new QPushButton(tr("Auto Tune"));
    m_autoTuneButton->setObjectName(QStringLiteral("rad2AutoTuneButton"));
    m_autoTuneButton->setCheckable(true);
    m_autoTuneButton->setAutoDefault(false);
    m_autoTuneButton->setAccessibleName(tr("RAD2 Auto Tune"));
    m_autoTuneButton->setToolTip(
        tr("Moves the dial onto a RAD2 station that is slightly off frequency (up to 90 Hz).\n"
           "It finds one station, then leaves the dial alone until you tune. Your transmit\n"
           "frequency moves too, so turn this off on a net."));
    ThemeManager::instance().applyStyleSheet(m_autoTuneButton,
        "QPushButton { color: {{color.text.primary}}; background: {{color.background.1}};"
        " border: 1px solid {{color.accent.dim}}; border-radius: 3px; font-size: 10px;"
        " padding: 2px 6px; }"
        "QPushButton:checked { background: #006040; color: #00ff88; border-color: #00a060; }");
    m_autoTuneButton->hide();
    connect(m_autoTuneButton, &QPushButton::toggled, this, &RadeApplet::autoTuneToggled);
    dataVbox->addWidget(m_autoTuneButton);

    dataVbox->addStretch();
    m_dataRows->hide();
    vbox->addWidget(m_dataRows);
    vbox->addStretch();
}

void RadeApplet::setRadeActive(bool on, const QString& label)
{
    m_active = on;
    m_modeLabel = label.isEmpty() ? QStringLiteral("RADE") : label;
    setRadeTuneHint(0);

    setHeardBy({});
    m_inactiveLabel->setVisible(!on);
    m_dataRows->setVisible(on);
    if (m_tuneHintLabel) {
        // Reserve arrow width only for RAD2; FreeDV (FDVU/FDVL) never emits a hint.
        m_tuneHintLabel->setVisible(on && m_modeLabel == QLatin1String("RAD2"));
    }

    if (!on) {
        m_statusLabel->setText({});
        m_snrLabel->setText(QStringLiteral("---"));
        ThemeManager::instance().applyStyleSheet(m_snrLabel, kMutedStyle);
        m_callsignLabel->hide();
        m_callsignLabel->clear();
        m_offsetLabel->hide();
    } else {
        // Show initial unsynced state — syncChanged fires once audio starts flowing
        const QString led = QStringLiteral("<font color='#505050'>○</font>");
        m_statusLabel->setText(m_modeLabel + QLatin1Char(' ') + led);
        m_callsignLabel->clear();
        m_callsignLabel->hide();
        m_offsetLabel->hide();
    }
}

void RadeApplet::setRadeSynced(bool synced)
{
    if (!m_active) return;
    if (synced) {
        setRadeTuneHint(0);
    }

    const QString led = synced
        ? QStringLiteral("<font color='#00ff88'>●</font>")
        : QStringLiteral("<font color='#505050'>○</font>");
    m_statusLabel->setText(m_modeLabel + QLatin1Char(' ') + led);

    if (!synced) {
        ThemeManager::instance().applyStyleSheet(m_snrLabel, kMutedStyle);
        m_snrLabel->setText(QStringLiteral("---"));
        m_offsetLabel->hide();
    } else {
        // New sync — clear callsign from previous transmission
        m_callsignLabel->clear();
        m_callsignLabel->hide();
    }
}

void RadeApplet::setRadeSnr(float snrDb)
{
    if (!m_active) return;
    const QString color = (snrDb < 5.0f) ? QStringLiteral("#e0e040")
                                          : QStringLiteral("#00ff88");
    ThemeManager::instance().applyStyleSheet(m_snrLabel,
        QString("QLabel { color: %1; font-size: 10px;"
                " background: transparent; border: none; padding: 0; margin: 0; }")
            .arg(color));
    m_snrLabel->setText(QString("%1dB").arg(qRound(snrDb)));
}

void RadeApplet::setRadeFreqOffset(float hz)
{
    if (!m_active) return;
    const QString sign = (hz >= 0) ? QStringLiteral("+") : QString{};
    m_offsetLabel->setText(
        QString("%1%2Hz").arg(sign).arg(static_cast<int>(hz)));
    m_offsetLabel->show();
}

void RadeApplet::setRadeTuneHint(int direction)
{
    if (!m_tuneHintLabel) {
        return;
    }
    const bool allowed = m_active && m_modeLabel == QLatin1String("RAD2");
    const int clamped = allowed ? std::clamp(direction, -1, 1) : 0;
    if (clamped == m_tuneHint) {
        return;
    }
    m_tuneHint = clamped;
    if (clamped > 0) {
        m_tuneHintLabel->setText(QStringLiteral("\u2192"));
        m_tuneHintLabel->setToolTip(tr("Tune up — received signal is slightly high"));
        m_tuneHintLabel->setAccessibleName(tr("Tune up"));
    } else if (clamped < 0) {
        m_tuneHintLabel->setText(QStringLiteral("\u2190"));
        m_tuneHintLabel->setToolTip(tr("Tune down — received signal is slightly low"));
        m_tuneHintLabel->setAccessibleName(tr("Tune down"));
    } else {
        m_tuneHintLabel->clear();
        m_tuneHintLabel->setToolTip(QString());
        m_tuneHintLabel->setAccessibleName(QString());
    }
    if (QAccessible::isActive()) {
        QAccessibleEvent event(m_tuneHintLabel, QAccessible::NameChanged);
        QAccessible::updateAccessibility(&event);
    }
}

void RadeApplet::setRadeCallsign(const QString& callsign)
{
    if (callsign.isEmpty()) {
        m_callsignLabel->clear();
        m_callsignLabel->hide();
    } else {
        m_callsignLabel->setText(m_textCaption.isEmpty()
                                 ? callsign
                                 : m_textCaption + QLatin1Char(' ') + callsign);
        m_callsignLabel->show();
    }
}

void RadeApplet::setHeardBy(const QString& stations)
{
    m_heardByLabel->setText(stations.isEmpty() ? QString() : tr("Heard by %1").arg(stations));
    m_heardByLabel->setVisible(!stations.isEmpty());
}

void RadeApplet::setAutoTune(bool offered, bool on)
{
    const QSignalBlocker blocker(m_autoTuneButton);
    m_autoTuneButton->setChecked(on);
    m_autoTuneButton->setVisible(offered);
}

void RadeApplet::setRadeTextCaption(const QString& caption)
{
    m_textCaption = caption;
}

} // namespace AetherSDR

#endif // HAVE_RADE_V2
