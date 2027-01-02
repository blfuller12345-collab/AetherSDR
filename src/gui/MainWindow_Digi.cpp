// The DIGI button beside DUAL on an IC-9700: one click to APRS and back.
// While it is lit the radio can transmit by itself, so it starts only once the
// radio is really on the packet channel, and lets go as soon as it isn't.
#include "MainWindow.h"

#include "Ax25HfPacketDecodeDialog.h"
#include "core/AppSettings.h"
#include "core/LogManager.h"
#include "models/AprsDigipeaterModel.h"
#include "models/SliceModel.h"

#include <QLabel>
#include <QMenu>
#include <QStatusBar>
#include <QTimer>

#include <cmath>
#include <utility>

namespace AetherSDR {

namespace {
constexpr auto kListenOnlyKey = "Ic9700DigiListenOnly";
constexpr double kAprsMhz = 144.390;
constexpr double kOffChannelMhz = 0.0005;
constexpr int kSettleMs = 1500;     // the radio's own report replaces a refused setting
constexpr int kCheckEveryMs = 250;
constexpr int kGiveUpMs = 6000;
constexpr int kUnkeyWaitMs = 300;
constexpr int kUnkeyTries = 20;

bool onPacketChannel(const SliceModel& slice)
{
    return std::abs(slice.frequency() - kAprsMhz) < kOffChannelMhz
        && slice.mode() == QLatin1String("DFM")
        && slice.repeaterOffsetDir() == QLatin1String("simplex")
        && !slice.xitOn();
}
} // namespace

void MainWindow::wireDigi()
{
    connect(&m_radioModel, &RadioModel::capabilitiesChanged, this, [this] { syncDigi(); });
    connect(&m_radioModel, &RadioModel::connectionStateChanged, this, [this](bool connected) {
        if (!connected) { stopDigi(false); }
        syncDigi();
    });
    connect(&m_radioModel, &RadioModel::sliceRemoved, this, [this](int) {
        QTimer::singleShot(0, this, [this] {
            if (m_digiState != DigiState::Off && !m_digiSlice) { stopDigi(false); }
        });
    });
}

void MainWindow::syncDigi()
{
    if (!m_digiLabel || m_shuttingDown) { return; }
    m_digiLabel->setVisible(m_radioModel.hasDualBandSwitch());
    const char* color = "#404858";
    QString state = tr("Off");
    if (m_digiState == DigiState::Starting) {
        color = "#8aa8c0";
        state = tr("Starting");
    } else if (m_digiState == DigiState::On) {
        // Amber: the radio can key by itself.
        color = m_digiRepeats ? "#ffb000" : "#00e060";
        state = m_digiRepeats ? tr("On, repeating") : tr("On, listening");
    }
    m_digiLabel->setText(m_digiState == DigiState::On && !m_digiRepeats ? tr("APRS") : tr("DIGI"));
    m_digiLabel->setStyleSheet(
        QStringLiteral("QLabel { color: %1; font-weight: bold; font-size: 24px; }").arg(QLatin1String(color)));
    m_digiLabel->setAccessibleDescription(state);
}

void MainWindow::toggleDigi()
{
    if (m_digiState == DigiState::Off) {
        startDigi();
    } else {
        stopDigi(true);
    }
}

void MainWindow::startDigi()
{
    const auto refuse = [this](const QString& why) { statusBar()->showMessage(why, 20000); };
    if (!m_radioModel.hasDualBandSwitch()) { return; }
    if (m_radioModel.isRadioTransmitting()) {
        refuse(tr("DIGI can't start while transmitting."));
        return;
    }
    SliceModel* slice = nullptr;
    for (SliceModel* each : m_radioModel.slices()) {
        if (each && each->isTxSlice()) { slice = each; }
    }
    if (!slice) {
        refuse(tr("DIGI needs the slice that transmits. Click TX on the 2m flag first."));
        return;
    }
    if (slice->frequency() < 144.0 || slice->frequency() > 148.0) {
        refuse(m_radioModel.dualBandsOpen()
            ? tr("DIGI works on 2m. Click SWAP first, so 2m transmits.")
            : tr("DIGI works on 2m. Put the radio on 2m first."));
        return;
    }
    if (slice->isLocked()) {
        refuse(tr("The frequency is locked. Unlock it, then click DIGI."));
        return;
    }
    if (const QString why = m_radioModel.packetAudioProblem(); !why.isEmpty()) {
        refuse(why);
        return;
    }

    m_digiSlice = slice;
    m_digiRepeats = AppSettings::instance().value(kListenOnlyKey, "False").toString() != "True";
    m_digiBack = {slice->frequency(), slice->mode(), slice->repeaterOffsetDir(), slice->fmToneMode(),
                  slice->squelchOn(), slice->squelchLevel()};
    m_digiState = DigiState::Starting;
    syncDigi();

    // Simplex before the tune: a repeater shift would put the packets 600 kHz off.
    if (slice->repeaterOffsetDir() != QLatin1String("simplex")) {
        slice->setRepeaterOffsetDir(QStringLiteral("simplex"));
    }
    if (slice->fmToneMode() != QLatin1String("off")) { slice->setFmToneMode(QStringLiteral("off")); }
    if (slice->xitOn()) { slice->setXit(false, 0); }
    if (slice->ritOn()) { slice->setRit(false, 0); }
    slice->setFrequency(kAprsMhz);
    slice->setMode(QStringLiteral("DFM"));
    slice->setSquelch(false, slice->squelchLevel());
    const quint64 token = ++m_digiToken;
    QTimer::singleShot(kSettleMs, this, [this, token] { finishDigiStart(token, kSettleMs); });
}

void MainWindow::finishDigiStart(quint64 token, int waitedMs)
{
    if (token != m_digiToken || m_digiState != DigiState::Starting) { return; }
    if (!m_digiSlice) {
        stopDigi(false);
        return;
    }
    if (!onPacketChannel(*m_digiSlice) || !m_digiSlice->isTxSlice()) {
        if (waitedMs < kGiveUpMs) {
            QTimer::singleShot(kCheckEveryMs, this, [this, token, waitedMs] {
                finishDigiStart(token, waitedMs + kCheckEveryMs);
            });
            return;
        }
        stopDigi(true);
        statusBar()->showMessage(tr("DIGI didn't start: the radio didn't go to 144.390 FM-D."), 20000);
        return;
    }
    QString why = m_radioModel.packetAudioProblem();
    if (why.isEmpty()) {
        Ax25HfPacketDecodeDialog* modem = ensureAx25HfPacketDecodeDialog();
        why = modem ? modem->startPacket(m_digiSlice, m_digiRepeats) : tr("The packet modem isn't available.");
    }
    if (!why.isEmpty()) {
        stopDigi(true);
        statusBar()->showMessage(why, 20000);
        return;
    }

    m_digiState = DigiState::On;
    m_digiLinks = new QObject(this);
    const auto moved = [this] {
        if (m_digiState != DigiState::On || (m_digiSlice && onPacketChannel(*m_digiSlice))) { return; }
        stopDigi(false);
        statusBar()->showMessage(tr("DIGI is off: the radio left 144.390 FM-D."), 15000);
    };
    connect(m_digiSlice, &SliceModel::frequencyChanged, m_digiLinks, moved);
    connect(m_digiSlice, &SliceModel::modeChanged, m_digiLinks, moved);
    connect(m_digiSlice, &SliceModel::repeaterOffsetDirChanged, m_digiLinks, moved);
    connect(m_digiSlice, &SliceModel::xitChanged, m_digiLinks, moved);
    connect(m_digiSlice, &SliceModel::txSliceChanged, m_digiLinks, [this](bool tx) {
        if (tx || m_digiState != DigiState::On) { return; }
        stopDigi(false);
        statusBar()->showMessage(tr("DIGI is off: 2m no longer transmits."), 15000);
    });
    if (m_digiRepeats) {
        // Switched off in the AetherModem window.
        connect(m_radioModel.aprsDigipeater(), &AprsDigipeaterModel::disarmed, m_digiLinks, [this] {
            QTimer::singleShot(0, this, [this] {
                if (m_digiState == DigiState::On && !m_radioModel.aprsDigipeater()->isEnabled()) {
                    stopDigi(false);
                }
            });
        });
    }
    syncDigi();
    qCInfo(lcProtocol) << "DIGI on, repeats:" << m_digiRepeats;
    statusBar()->showMessage(m_digiRepeats
        ? tr("DIGI is on. The radio repeats packets on 144.390 by itself until you click DIGI again.")
        : tr("APRS is on, listening only. Tools > AetherModem shows the stations."), 15000);
}

void MainWindow::stopDigi(bool goBack)
{
    if (m_digiState == DigiState::Off) { return; }
    // Off first: nothing below may look like the radio wandering away.
    m_digiState = DigiState::Off;
    const quint64 token = ++m_digiToken;
    if (QObject* links = std::exchange(m_digiLinks, nullptr)) { links->deleteLater(); }   // may be its caller
    if (m_ax25HfPacketDecodeDialog) { m_ax25HfPacketDecodeDialog->stopPacket(); }
    syncDigi();
    qCInfo(lcProtocol) << "DIGI off, goes back:" << goBack;
    if (goBack) {
        returnFromDigi(token, kUnkeyTries);
    } else {
        m_digiSlice.clear();
    }
}

// A packet may still be going out. Retuning under it would move it elsewhere.
void MainWindow::returnFromDigi(quint64 token, int triesLeft)
{
    if (token != m_digiToken || m_digiState != DigiState::Off || !m_digiSlice) { return; }
    if (m_radioModel.isRadioTransmitting() && triesLeft > 0) {
        QTimer::singleShot(kUnkeyWaitMs, this, [this, token, triesLeft] { returnFromDigi(token, triesLeft - 1); });
        return;
    }
    SliceModel* slice = m_digiSlice;
    m_digiSlice.clear();
    if (m_radioModel.isRadioTransmitting()) {
        statusBar()->showMessage(tr("DIGI is off, but the radio still transmits. Click TX to stop it."), 20000);
        return;
    }
    // Out of DATA mode first: that gives the radio's own microphone back.
    slice->setMode(m_digiBack.mode);
    slice->setFrequency(m_digiBack.mhz);
    if (slice->repeaterOffsetDir() != m_digiBack.offsetDir) { slice->setRepeaterOffsetDir(m_digiBack.offsetDir); }
    if (slice->fmToneMode() != m_digiBack.toneMode) { slice->setFmToneMode(m_digiBack.toneMode); }
    slice->setSquelch(m_digiBack.squelchOn, m_digiBack.squelchLevel);
}

void MainWindow::showDigiMenu(const QPoint& globalPos)
{
    QMenu menu(this);
    const bool listenOnly = AppSettings::instance().value(kListenOnlyKey, "False").toString() == "True";
    const auto choose = [this](bool only) {
        auto& settings = AppSettings::instance();
        settings.setValue(kListenOnlyKey, only ? "True" : "False");
        settings.save();
        if (m_digiState != DigiState::Off) {
            stopDigi(true);
            statusBar()->showMessage(tr("Changed. Click DIGI to start it again."), 8000);
        }
    };
    QAction* repeat = menu.addAction(tr("Repeat packets (the radio transmits by itself)"), this,
                                     [choose] { choose(false); });
    repeat->setCheckable(true);
    repeat->setChecked(!listenOnly);
    QAction* listen = menu.addAction(tr("Only listen to APRS"), this, [choose] { choose(true); });
    listen->setCheckable(true);
    listen->setChecked(listenOnly);
    menu.addSeparator();
    Ax25HfPacketDecodeDialog* modem = ensureAx25HfPacketDecodeDialog();
    QAction* beacon = menu.addAction(tr("Send my beacon while repeating"));
    beacon->setCheckable(true);
    beacon->setChecked(modem && modem->digiBeaconWanted());
    beacon->setEnabled(modem && !listenOnly);
    connect(beacon, &QAction::toggled, this, [modem = QPointer<Ax25HfPacketDecodeDialog>(modem)](bool on) {
        if (modem) { modem->setDigiBeaconWanted(on); }
    });
    menu.addSeparator();
    menu.addAction(tr("Open AetherModem..."), this, &MainWindow::showAx25HfPacketDecodeDialog);
    menu.exec(globalPos);
}

} // namespace AetherSDR
