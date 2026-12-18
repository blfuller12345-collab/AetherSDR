// MainWindow_Beacon.cpp — 2m CW beacon on its own slice (w5blf-custom).
// The BCN button in the status bar turns the beacon on and off; right-click
// it, View → Beacon Settings, or "Beacon..." in a slice's TX antenna menu
// opens the settings. FlexBeaconController does the work.

#include "MainWindow.h"
#include "FlexBeaconController.h"

#include "models/RadioModel.h"
#ifdef HAVE_MQTT
#include "core/MqttClient.h"
#endif

#include <QAction>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

namespace AetherSDR {

FlexBeaconController* MainWindow::flexBeacon()
{
    if (m_flexBeacon) {
        return m_flexBeacon;
    }
    m_flexBeacon = new FlexBeaconController(m_radioModel, this);
    connect(m_flexBeacon, &FlexBeaconController::changed, this, &MainWindow::updateBeaconButton);
    m_radioModel.setOperatorTxGate([this](const TxCoordinator::Request* request) {
        if (!m_flexBeacon || !m_flexBeacon->blocksOperatorTransmit(request)) {
            return true;
        }
        QTimer::singleShot(0, this, &MainWindow::askBeaconOffForTransmit);
        return false;
    });
    return m_flexBeacon;
}

void MainWindow::setupFlexBeaconMqtt()
{
#ifdef HAVE_MQTT
    FlexBeaconController* beacon = flexBeacon();
    beacon->setMqttClient(m_mqttClient);
    connect(m_mqttClient, &MqttClient::messageReceived, beacon,
            &FlexBeaconController::handleMqttMessage);
#endif
}

void MainWindow::setupBeaconStatusButton(QHBoxLayout* hbox)
{
    m_beaconButton = new QPushButton(tr("BCN OFF"));
    m_beaconButton->setObjectName(QStringLiteral("w5blfBeaconButton"));
    m_beaconButton->setFlat(true);
    m_beaconButton->setCursor(Qt::PointingHandCursor);
    m_beaconButton->setAccessibleName(tr("2m beacon"));
    m_beaconButton->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_beaconButton, &QPushButton::clicked, this, [this] {
        FlexBeaconController* beacon = flexBeacon();
        beacon->setEnabled(!beacon->isEnabled());
    });
    connect(m_beaconButton, &QPushButton::customContextMenuRequested, this,
            [this](const QPoint&) { showFlexBeaconDialog(); });
    hbox->addWidget(m_beaconButton);
    updateBeaconButton();
}

void MainWindow::setupFlexBeaconMenu(QMenu* viewMenu)
{
    QAction* act = viewMenu->addAction(tr("Beacon Settings..."));
    connect(act, &QAction::triggered, this, &MainWindow::showFlexBeaconDialog);
}

void MainWindow::updateBeaconButton()
{
    if (!m_beaconButton) {
        return;
    }
    FlexBeaconController* beacon = flexBeacon();
    m_beaconButton->setText(beacon->shortStatus());
    m_beaconButton->setToolTip(tr("2m beacon: %1\nClick to turn on or off. Right-click for settings.")
                                   .arg(beacon->statusText()));
    QString color = QStringLiteral("rgba(255,255,255,128)");
    switch (beacon->state()) {
    case FlexBeaconController::State::Keying:
    case FlexBeaconController::State::Tone:
    case FlexBeaconController::State::Gap:
        color = QStringLiteral("#22c55e");
        break;
    case FlexBeaconController::State::Starting:
    case FlexBeaconController::State::WaitSos:
    case FlexBeaconController::State::Paused:
    case FlexBeaconController::State::Hold:
        color = QStringLiteral("#eab308");
        break;
    default:
        if (beacon->isEnabled()) {
            color = QStringLiteral("#eab308");
        }
        break;
    }
    m_beaconButton->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; border: none; color: %1; "
        "font-weight: bold; font-size: 12px; padding: 0px 4px; }").arg(color));
}

void MainWindow::askBeaconOffForTransmit()
{
    if (m_beaconAskOpen || !m_flexBeacon) {
        return;
    }
    m_beaconAskOpen = true;
    auto* box = new QMessageBox(QMessageBox::Question, tr("Beacon is on"),
        tr("The 2m beacon is on and holds the transmitter.\n\n"
           "Turn the beacon off and transmit?\n\n"
           "It comes back on by itself 30 minutes after your last transmission. "
           "After you click Yes, give SOS a few seconds to switch the station back, "
           "then key again."),
        QMessageBox::Yes | QMessageBox::No, this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setDefaultButton(QMessageBox::No);
    connect(box, &QMessageBox::finished, this, [this](int result) {
        m_beaconAskOpen = false;
        if (result == QMessageBox::Yes && m_flexBeacon) {
            m_flexBeacon->operatorTookOver();
        }
    });
    box->open();
}

void MainWindow::showFlexBeaconDialog()
{
    if (auto* open = findChild<QDialog*>(QStringLiteral("w5blfBeaconDialog"))) {
        open->raise();
        open->activateWindow();
        return;
    }
    FlexBeaconController* beacon = flexBeacon();
    auto* dlg = new QDialog(this);
    dlg->setObjectName(QStringLiteral("w5blfBeaconDialog"));
    dlg->setWindowTitle(tr("2m Beacon"));
    dlg->setAttribute(Qt::WA_DeleteOnClose);

    const FlexBeaconSettings s = beacon->settings();
    auto* freq = new QDoubleSpinBox(dlg);
    freq->setDecimals(4);
    freq->setRange(FlexBeaconSettings::kMinMhz, FlexBeaconSettings::kMaxMhz);
    freq->setSingleStep(0.0001);
    freq->setSuffix(tr(" MHz"));
    freq->setValue(s.frequencyMhz);
    auto* message = new QLineEdit(s.message, dlg);
    auto* wpm = new QSpinBox(dlg);
    wpm->setRange(5, FlexBeaconSettings::kMaxWpm);
    wpm->setSuffix(tr(" wpm"));
    wpm->setValue(s.wpm);
    auto* tone = new QSpinBox(dlg);
    tone->setRange(0, 30);
    tone->setSuffix(tr(" s"));
    tone->setValue(s.toneSeconds);
    auto* gap = new QSpinBox(dlg);
    gap->setRange(1, 120);
    gap->setSuffix(tr(" s"));
    gap->setValue(s.gapSeconds);
    auto* drive = new QSpinBox(dlg);
    drive->setRange(1, FlexBeaconSettings::kMaxDrivePercent);
    drive->setSuffix(tr(" %"));
    drive->setValue(s.drivePercent);

    auto* form = new QFormLayout;
    form->addRow(tr("Frequency:"), freq);
    form->addRow(tr("Message:"), message);
    form->addRow(tr("CW speed:"), wpm);
    form->addRow(tr("Long tone:"), tone);
    form->addRow(tr("Pause between sends:"), gap);
    form->addRow(tr("Drive (about 10 W at 33%):"), drive);

    auto* status = new QLabel(dlg);
    status->setWordWrap(true);
    auto* onOff = new QPushButton(dlg);
    auto refresh = [beacon, status, onOff] {
        status->setText(QObject::tr("Status: %1").arg(beacon->statusText()));
        onOff->setText(beacon->isEnabled() ? QObject::tr("Turn Beacon OFF")
                                           : QObject::tr("Turn Beacon ON"));
    };
    refresh();
    connect(beacon, &FlexBeaconController::changed, dlg, refresh);
    connect(onOff, &QPushButton::clicked, dlg, [beacon] { beacon->setEnabled(!beacon->isEnabled()); });

    auto* note = new QLabel(tr("Frequency is limited to 144.275-144.300 MHz, where a beacon may run "
                               "unattended. Drive is capped at 34% (about 10 W). Saving while the "
                               "beacon runs reopens its slice with the new settings."), dlg);
    note->setWordWrap(true);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Close, dlg);
    connect(buttons, &QDialogButtonBox::rejected, dlg, &QDialog::close);
    connect(buttons, &QDialogButtonBox::accepted, dlg, [beacon, freq, message, wpm, tone, gap, drive] {
        FlexBeaconSettings n;
        n.frequencyMhz = freq->value();
        n.message = message->text();
        n.wpm = wpm->value();
        n.toneSeconds = tone->value();
        n.gapSeconds = gap->value();
        n.drivePercent = drive->value();
        beacon->applySettings(n);
        message->setText(beacon->settings().message);
    });

    auto* layout = new QVBoxLayout(dlg);
    layout->addLayout(form);
    layout->addWidget(note);
    layout->addWidget(status);
    layout->addWidget(onOff);
    layout->addWidget(buttons);
    dlg->show();
}

} // namespace AetherSDR
