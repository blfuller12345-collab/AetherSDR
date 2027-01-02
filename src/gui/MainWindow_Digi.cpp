// The DIGI button beside DUAL on an IC-9700: one click to APRS and back.
// While it is lit the radio can transmit by itself, so it starts only once the
// radio is really on the packet channel, and lets go as soon as it isn't.
#include "MainWindow.h"

#include "Ax25HfPacketDecodeDialog.h"
#include "core/AppSettings.h"
#include "core/LogManager.h"
#include "core/MqttSettings.h"
#include "models/AprsDigipeaterModel.h"
#include "models/SliceModel.h"
#include "models/TransmitModel.h"

#include <QJsonDocument>
#include <QJsonObject>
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
constexpr int kSwapBackMs = 1000;
// The radio's dial lock outlives this program, so what DIGI locked is noted.
constexpr auto kLockedByDigiKey = "Ic9700DigiLockedDial";
constexpr auto kWeatherOffKey = "Ic9700DigiNoWeather";
constexpr int kWeatherSsid = 13;
constexpr int kFirstWeatherMs = 20 * 1000;
constexpr int kWeatherEveryMs = 10 * 60 * 1000;
constexpr qint64 kWeatherTooOldMs = 5 * 60 * 1000;   // SOS sends one every minute
constexpr int kHoldCheckMs = 2000;
constexpr int kDigiPowerPercent = 50;                // 50 W: the IC-9700 makes 100 W on 2m
constexpr auto kDigiPowerKey = "Ic9700DigiPower";    // as the operator last left it while DIGI ran
constexpr int kBandSettleMs = 4000;                  // the new band's own power has been read by then
constexpr auto kPowerBackKey = "Ic9700DigiPowerBack";
constexpr qint64 kPermitSilentMs = 60 * 1000;        // SOS repeats it every 5 seconds

bool on2m(const SliceModel& slice)
{
    return slice.frequency() >= 144.0 && slice.frequency() <= 148.0;
}

void noteDigiLock(bool locked)
{
    auto& settings = AppSettings::instance();
    settings.setValue(kLockedByDigiKey, locked ? "True" : "False");
    settings.save();
}

bool lockedByDigi()
{
    return AppSettings::instance().value(kLockedByDigiKey, "False").toString() == "True";
}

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
        if (!connected || !lockedByDigi()) { return; }
        // The program went away while DIGI ran, and left the dial locked.
        QTimer::singleShot(kGiveUpMs, this, [this] {
            if (m_digiState != DigiState::Off || !lockedByDigi() || !m_radioModel.hasDualBandSwitch()) { return; }
            if (SliceModel* slice = digiTxSlice()) { unlockDigi(slice); }
        });
    });
    // Also finds what a closed or crashed program left behind, and waits until
    // the radio is on 2m: each band of the IC-9700 has its own power.
    bool known = false;
    const int left = AppSettings::instance().value(kPowerBackKey, "-1").toString().toInt(&known);
    m_digiPowerBack = known ? left : -1;
    auto* powerTimer = new QTimer(this);
    connect(powerTimer, &QTimer::timeout, this, &MainWindow::restoreDigiPower);
    powerTimer->start(kHoldCheckMs);
    m_digiHoldTimer = new QTimer(this);
    connect(m_digiHoldTimer, &QTimer::timeout, this, &MainWindow::checkDigiHold);
    connect(m_digiHoldTimer, &QTimer::timeout, this, &MainWindow::noteDigiPower);
    m_digiWeatherTimer = new QTimer(this);
    connect(m_digiWeatherTimer, &QTimer::timeout, this, &MainWindow::sendDigiWeather);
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
        color = m_digiHeld ? "#ff5050" : (m_digiRepeats ? "#ffb000" : "#00e060");
        state = m_digiHeld ? tr("On hold, not transmitting")
                           : (m_digiRepeats ? tr("On, repeating") : tr("On, listening"));
    }
    m_digiLabel->setText(m_digiState == DigiState::On && !m_digiRepeats ? tr("APRS")
                         : (m_digiState == DigiState::On && m_digiHeld ? tr("HOLD") : tr("DIGI")));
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
    SliceModel* slice = digiTxSlice();
    if (!slice) {
        refuse(tr("DIGI needs the slice that transmits. Click TX on the 2m flag first."));
        return;
    }
    SliceModel* other = nullptr;
    if (!on2m(*slice) && m_radioModel.dualBandsOpen()) {
        for (SliceModel* each : m_radioModel.slices()) {
            if (each && each != slice && on2m(*each)) { other = each; }
        }
        if (!other) {
            refuse(tr("DIGI works on 2m, and neither band is on 2m. Tune one of them to 2m first."));
            return;
        }
    }
    if (slice->isLocked() && lockedByDigi()) { unlockDigi(slice); }
    if (slice->isLocked()) {
        refuse(tr("The frequency is locked. Unlock it, then click DIGI."));
        return;
    }
    if (const QString why = m_radioModel.packetAudioProblem(); !why.isEmpty()) {
        refuse(why);
        return;
    }

    m_digiRepeats = AppSettings::instance().value(kListenOnlyKey, "False").toString() != "True";
    m_digiState = DigiState::Starting;
    const quint64 token = ++m_digiToken;
    const auto save = [this, slice] {
        m_digiBack = {slice->frequency(), slice->mode(), slice->repeaterOffsetDir(), slice->fmToneMode(),
                      slice->squelchOn(), slice->squelchLevel()};
    };
    if (on2m(*slice)) {
        m_digiSlice = slice;
        save();
        tuneDigi();
    } else if (other) {
        // The radio swaps its bands, and 2m becomes the slice that transmits.
        m_digiSlice.clear();
        m_digiBack = {};
        m_digiBack.swapBands = true;
        other->setTxSlice(true);
        QTimer::singleShot(kCheckEveryMs, this, [this, token] { waitForDigiBand(token, kCheckEveryMs); });
    } else {
        m_digiSlice = slice;
        save();
        m_digiBack.otherBand = true;
        slice->setFrequency(kAprsMhz);
        QTimer::singleShot(kCheckEveryMs, this, [this, token] { waitForDigiBand(token, kCheckEveryMs); });
    }
    syncDigi();
}

SliceModel* MainWindow::digiTxSlice() const
{
    for (SliceModel* each : m_radioModel.slices()) {
        if (each && each->isTxSlice()) { return each; }
    }
    return nullptr;
}

// DIGI was clicked on 440. Nothing is set up for packet before the radio itself
// says that 2m is the band it transmits on.
void MainWindow::waitForDigiBand(quint64 token, int waitedMs)
{
    if (token != m_digiToken || m_digiState != DigiState::Starting) { return; }
    SliceModel* slice = digiTxSlice();
    if (slice && on2m(*slice) && waitedMs >= kBandSettleMs) {
        if (!m_digiSlice) {
            m_digiSlice = slice;
            m_digiBack = {slice->frequency(), slice->mode(), slice->repeaterOffsetDir(), slice->fmToneMode(),
                          slice->squelchOn(), slice->squelchLevel(), false, true};
        }
        if (slice->isLocked()) {
            stopDigi(true);
            statusBar()->showMessage(tr("The 2m frequency is locked. Unlock it, then click DIGI."), 20000);
            return;
        }
        tuneDigi();
        return;
    }
    if (waitedMs < kGiveUpMs) {
        QTimer::singleShot(kCheckEveryMs, this, [this, token, waitedMs] {
            waitForDigiBand(token, waitedMs + kCheckEveryMs);
        });
        return;
    }
    // Still on 440, so there is nothing to put back.
    stopDigi(false);
    statusBar()->showMessage(tr("DIGI didn't start: the radio didn't change to 2m. Put it on 2m, then click DIGI."),
                             20000);
}

void MainWindow::tuneDigi()
{
    SliceModel* slice = m_digiSlice;
    if (!slice) { return; }
    // Simplex before the tune: a repeater shift would put the packets 600 kHz off.
    if (slice->repeaterOffsetDir() != QLatin1String("simplex")) {
        slice->setRepeaterOffsetDir(QStringLiteral("simplex"));
    }
    if (slice->fmToneMode() != QLatin1String("off")) { slice->setFmToneMode(QStringLiteral("off")); }
    if (slice->xitOn()) { slice->setXit(false, 0); }
    if (slice->ritOn()) { slice->setRit(false, 0); }
    lowerDigiPower();
    slice->setFrequency(kAprsMhz);
    slice->setMode(QStringLiteral("DFM"));
    slice->setSquelch(false, slice->squelchLevel());
    const quint64 token = ++m_digiToken;
    QTimer::singleShot(kSettleMs, this, [this, token] { finishDigiStart(token, kSettleMs); });
}

void MainWindow::lowerDigiPower()
{
    if (!m_digiRepeats) { return; }
    TransmitModel& tx = m_radioModel.transmitModel();
    if (m_digiPowerBack < 0) {   // else the power from before is still to be put back
        m_digiPowerBack = tx.rfPower();
        auto& settings = AppSettings::instance();
        settings.setValue(kPowerBackKey, QString::number(m_digiPowerBack));
        settings.save();
    }
    bool known = false;
    const int saved = AppSettings::instance().value(kDigiPowerKey, QString()).toString().toInt(&known);
    m_digiPower = known && saved >= 1 && saved <= 100 ? saved : kDigiPowerPercent;
    m_digiPowerTaken = false;
    tx.setRfPower(m_digiPower);
}

// Power changed while DIGI runs belongs to DIGI and is used next time. Only what
// the radio itself reports counts, and only once it has reported DIGI's own
// power: a late reading of the operator's power must not be taken for it.
void MainWindow::noteDigiPower()
{
    const TransmitModel& tx = m_radioModel.transmitModel();
    if (m_digiState != DigiState::On || !m_digiRepeats || !m_digiSlice || !onPacketChannel(*m_digiSlice)
        || !m_digiSlice->isTxSlice() || !tx.rfPowerIsFromRadio()) { return; }
    const int now = tx.rfPower();
    if (!m_digiPowerTaken) {
        m_digiPowerTaken = std::abs(now - m_digiPower) <= 1;
        return;
    }
    if (now < 1 || std::abs(now - m_digiPower) <= 1) { return; }
    m_digiPower = now;
    auto& settings = AppSettings::instance();
    settings.setValue(kDigiPowerKey, QString::number(now));
    settings.save();
}

void MainWindow::restoreDigiPower()
{
    if (m_digiPowerBack < 0 || m_digiState != DigiState::Off || !m_radioModel.isConnected()
        || !m_radioModel.hasDualBandSwitch() || m_radioModel.isRadioTransmitting()) { return; }
    const SliceModel* slice = digiTxSlice();
    TransmitModel& tx = m_radioModel.transmitModel();
    if (!slice || !on2m(*slice) || !tx.haveTransmitStatus()) { return; }
    const int back = m_digiPowerBack;
    m_digiPowerBack = -1;
    auto& settings = AppSettings::instance();
    settings.setValue(kPowerBackKey, "-1");
    settings.save();
    tx.setRfPower(back);
}

// Locks 144.390 here and on the radio's own knob. The radio has one lock for
// both bands; here only the 2m flag shows it, so 440 can still be tuned.
void MainWindow::lockDigi()
{
    if (!m_digiSlice) { return; }
    noteDigiLock(true);
    for (SliceModel* each : m_radioModel.slices()) {
        if (!each || each == m_digiSlice) { continue; }
        connect(each, &SliceModel::lockedChanged, m_digiLinks, [this, each = QPointer<SliceModel>(each)](bool locked) {
            if (!locked) { return; }
            QTimer::singleShot(0, this, [this, each] {
                if (!each || m_digiState != DigiState::On) { return; }
                SliceDelta open;
                open.locked = false;
                each->applyChanges(open);
            });
        });
    }
    m_digiSlice->setLocked(true);
}

void MainWindow::unlockDigi(SliceModel* slice)
{
    if (!slice || !lockedByDigi() || !m_radioModel.isConnected()) { return; }
    slice->setLocked(false);
    // Kept until the radio had time to take it: a program that closes now
    // unlocks the dial at its next start.
    QTimer::singleShot(2000, this, [this] {
        if (m_digiState != DigiState::On && m_radioModel.isConnected()) { noteDigiLock(false); }
    });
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
        m_digiHeld = m_digiRepeats && !digiMayTransmit();
        why = modem ? modem->startPacket(m_digiSlice, m_digiRepeats && !m_digiHeld)
                    : tr("The packet modem isn't available.");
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
                if (m_digiState == DigiState::On && !m_digiHeld && !m_radioModel.aprsDigipeater()->isEnabled()) {
                    stopDigi(false);
                }
            });
        });
    }
    connect(m_radioModel.aprsDigipeater(), &AprsDigipeaterModel::heard, m_digiLinks,
            [this](const QString&, const QString& line) { publishDigiHeard(line); });
    lockDigi();
    if (m_digiRepeats) {
        m_digiWeatherTimer->start(kFirstWeatherMs);
        m_digiHoldTimer->start(kHoldCheckMs);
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
    if (m_digiWeatherTimer) { m_digiWeatherTimer->stop(); }
    if (m_digiHoldTimer) { m_digiHoldTimer->stop(); }
    m_digiHeld = false;
    if (m_ax25HfPacketDecodeDialog) { m_ax25HfPacketDecodeDialog->stopPacket(); }
    unlockDigi(m_digiSlice);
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
    if (m_radioModel.isRadioTransmitting()) {
        m_digiSlice.clear();
        statusBar()->showMessage(tr("DIGI is off, but the radio still transmits. Click TX to stop it."), 20000);
        return;
    }
    restoreDigiPower();   // before the band changes
    if (m_digiBack.otherBand) {
        // 2m must not stay in DATA mode: the radio's own microphone is off there.
        slice->setMode(QStringLiteral("FM"));
        slice->setFrequency(m_digiBack.mhz);
        QTimer::singleShot(kSettleMs, this, [this, token] { restoreAfterDigi(token, kSettleMs); });
        return;
    }
    // Out of DATA mode first: that gives the radio's own microphone back.
    slice->setMode(m_digiBack.mode);
    slice->setFrequency(m_digiBack.mhz);
    restoreAfterDigi(token, kGiveUpMs);
}

// The rest of what DIGI changed, once the radio is back on its old frequency.
void MainWindow::restoreAfterDigi(quint64 token, int waitedMs)
{
    if (token != m_digiToken || m_digiState != DigiState::Off || !m_digiSlice) { return; }
    SliceModel* slice = m_digiSlice;
    if (m_digiBack.otherBand) {
        if (std::abs(slice->frequency() - m_digiBack.mhz) > kOffChannelMhz) {
            if (waitedMs < kGiveUpMs) {
                QTimer::singleShot(kCheckEveryMs, this, [this, token, waitedMs] {
                    restoreAfterDigi(token, waitedMs + kCheckEveryMs);
                });
                return;
            }
            m_digiSlice.clear();
            statusBar()->showMessage(tr("DIGI is off, but the radio didn't go back to 440."), 20000);
            return;
        }
        slice->setMode(m_digiBack.mode);
    }
    m_digiSlice.clear();
    if (slice->repeaterOffsetDir() != m_digiBack.offsetDir) { slice->setRepeaterOffsetDir(m_digiBack.offsetDir); }
    if (slice->fmToneMode() != m_digiBack.toneMode) { slice->setFmToneMode(m_digiBack.toneMode); }
    slice->setSquelch(m_digiBack.squelchOn, m_digiBack.squelchLevel);
    if (!m_digiBack.swapBands) { return; }
    // TX goes back to 440 once the radio has taken the 2m settings.
    QTimer::singleShot(kSwapBackMs, this, [this, token] {
        if (token != m_digiToken || m_digiState != DigiState::Off || !m_radioModel.dualBandsOpen()
            || m_radioModel.isRadioTransmitting()) { return; }
        SliceModel* tx = digiTxSlice();
        if (!tx || !on2m(*tx)) { return; }
        for (SliceModel* each : m_radioModel.slices()) {
            if (each && each != tx) {
                each->setTxSlice(true);
                return;
            }
        }
    });
}

// Readings from SOS: the Davis, or KLBX for what the Davis doesn't send.
void MainWindow::takeDigiWeather(const QByteArray& payload)
{
    const QJsonObject o = QJsonDocument::fromJson(payload).object();
    const auto number = [&o](const char* key, double unknown) {
        return o.value(QLatin1String(key)).toDouble(unknown);
    };
    aprs::WeatherReport wx;
    wx.temperatureF = number("tempF", wx.temperatureF);
    wx.windMph = number("windMph", wx.windMph);
    wx.gustMph = number("gustMph", wx.gustMph);
    wx.windDirDeg = qRound(number("windDeg", wx.windDirDeg));
    wx.humidityPct = qRound(number("humidity", wx.humidityPct));
    wx.rainHourIn = number("rain1hIn", wx.rainHourIn);
    wx.rain24hIn = number("rain24hIn", wx.rain24hIn);
    wx.rainMidnightIn = number("rainDayIn", wx.rainMidnightIn);
    const double inHg = number("baroInHg", -1.0);
    wx.pressureMbar = inHg > 25.0 && inHg < 32.0 ? inHg * 33.8639 : -1.0;
    wx.valid = !aprs::encodeWeather(wx).isEmpty();
    if (!wx.valid) { return; }
    m_digiWeather.report = wx;
    m_digiWeather.source = o.value(QLatin1String("source")).toString().simplified().left(24);
    m_digiWeather.age.start();
}

void MainWindow::sendDigiWeather()
{
    // SOS sends once a minute, so right after the program starts there may be no
    // reading yet. Ask again soon instead of waiting for the next regular report.
    if (!m_digiWeather.report.valid && m_digiState == DigiState::On) {
        m_digiWeatherTimer->start(kFirstWeatherMs);
        return;
    }
    if (m_digiWeatherTimer->interval() != kWeatherEveryMs) { m_digiWeatherTimer->start(kWeatherEveryMs); }
    if (m_digiState != DigiState::On || !m_digiRepeats || m_digiHeld || !m_digiSlice || !onPacketChannel(*m_digiSlice)
        || AppSettings::instance().value(kWeatherOffKey, "False").toString() == "True") { return; }
    if (!m_digiWeather.report.valid || !m_digiWeather.age.isValid()
        || m_digiWeather.age.elapsed() > kWeatherTooOldMs) {
        qCInfo(lcProtocol) << "DIGI weather not sent: nothing recent from SOS";
        statusBar()->showMessage(tr("No APRS weather sent: SOS has not sent a reading in the last 5 minutes."), 15000);
        return;
    }
    if (!m_radioModel.aprsDigipeater()->sendWeather(m_digiWeather.report, m_digiWeather.source, kWeatherSsid)) {
        statusBar()->showMessage(
            tr("No APRS weather sent: type your GRID on the APRS tab of Tools > AetherModem."), 20000);
    }
}

// What the radio itself heard, for the propagation page. Received packets only.
void MainWindow::publishDigiHeard(const QString& line)
{
#ifdef HAVE_MQTT
    if (m_digiState != DigiState::On || !m_digiSlice || !onPacketChannel(*m_digiSlice) || !m_mqttClient
        || !m_mqttClient->isConnected()) { return; }
    m_mqttClient->publish(QString(kAprsHeardTopic), line.toUtf8());
#else
    Q_UNUSED(line);
#endif
}

void MainWindow::takeDigiPermit(const QByteArray& payload)
{
    m_digiPermit = QString::fromUtf8(payload).simplified().left(80);
    m_digiPermitAge.start();
    checkDigiHold();
}

// Without SOS there is nothing to ask. Once SOS has spoken, its silence counts
// as no: the coax could open and nobody would say so.
bool MainWindow::digiMayTransmit() const
{
    return !m_digiPermitAge.isValid()
        || (m_digiPermit == QLatin1String("ok") && m_digiPermitAge.elapsed() < kPermitSilentMs);
}

// The radio stays on 144.390 and keeps listening. It sends again by itself.
void MainWindow::checkDigiHold()
{
    if (m_digiState != DigiState::On || !m_digiRepeats || !m_digiSlice) { return; }
    const bool hold = !digiMayTransmit();
    if (hold == m_digiHeld) { return; }
    Ax25HfPacketDecodeDialog* modem = ensureAx25HfPacketDecodeDialog();
    if (!modem) { return; }
    m_digiHeld = hold;   // first: switching the repeating off must not look like the operator did
    QString why;
    if (hold) {
        modem->stopPacket();
        why = modem->startPacket(m_digiSlice, false);
    } else {
        why = modem->startPacket(m_digiSlice, true);
    }
    qCInfo(lcProtocol) << "DIGI hold:" << hold << m_digiPermit;
    if (!why.isEmpty()) {
        stopDigi(false);
        statusBar()->showMessage(why, 20000);
        return;
    }
    syncDigi();
    if (hold) {
        statusBar()->showMessage(m_digiPermitAge.elapsed() < kPermitSilentMs
            ? tr("DIGI is on hold, listening only: %1").arg(m_digiPermit)
            : tr("DIGI is on hold, listening only: SOS stopped reporting."), 20000);
    } else {
        statusBar()->showMessage(tr("DIGI is repeating again."), 10000);
    }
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
    QAction* weather = menu.addAction(tr("Send my weather every 10 minutes (-%1)").arg(kWeatherSsid));
    weather->setCheckable(true);
    weather->setChecked(AppSettings::instance().value(kWeatherOffKey, "False").toString() != "True");
    weather->setEnabled(!listenOnly);
    connect(weather, &QAction::toggled, this, [](bool on) {
        auto& settings = AppSettings::instance();
        settings.setValue(kWeatherOffKey, on ? "False" : "True");
        settings.save();
    });
    menu.addSeparator();
    menu.addAction(tr("Open AetherModem..."), this, &MainWindow::showAx25HfPacketDecodeDialog);
    menu.exec(globalPos);
}

} // namespace AetherSDR
