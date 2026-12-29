#include "FlexBeaconController.h"

#include "core/AppSettings.h"
#include "core/LogManager.h"
#ifdef HAVE_MQTT
#include "core/MqttClient.h"
#endif
#include "models/CwxModel.h"
#include "models/RadioModel.h"
#include "models/SliceModel.h"
#include "models/TransmitModel.h"
#include "models/TxController.h"

#include <QDateTime>
#include <QLoggingCategory>

#include <algorithm>
#include <cmath>

namespace AetherSDR {

namespace {

constexpr int kTickMs = 250;
constexpr qint64 kSosStaleMs = 15000;
constexpr qint64 kRepublishMs = 5000;
constexpr qint64 kHoldMs = 30LL * 60 * 1000;
constexpr qint64 kStartTimeoutMs = 20000;
constexpr qint64 kRetryMs = 60000;
constexpr qint64 kConnectSettleMs = 20000;
constexpr qint64 kCwQuietDoneMs = 1500;
constexpr qint64 kCwNoStartMs = 6000;
const QString kBeaconAntenna = QStringLiteral("XVTB");

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

QString settingString(const QString& key, const QString& fallback)
{
    return AppSettings::instance().value(QStringLiteral("FlexBeacon/") + key, fallback).toString();
}

int settingInt(const QString& key, int fallback)
{
    bool ok = false;
    const int v = settingString(key, QString::number(fallback)).toInt(&ok);
    return ok ? v : fallback;
}

void setSetting(const QString& key, const QString& value)
{
    AppSettings::instance().setValue(QStringLiteral("FlexBeacon/") + key, value);
}

} // namespace

FlexBeaconSettings FlexBeaconSettings::load()
{
    FlexBeaconSettings s;
    bool ok = false;
    const double mhz = settingString(QStringLiteral("FrequencyMhz"), QString::number(s.frequencyMhz, 'f', 6)).toDouble(&ok);
    if (ok) { s.frequencyMhz = mhz; }
    s.message = settingString(QStringLiteral("Message"), s.message);
    s.wpm = settingInt(QStringLiteral("Wpm"), s.wpm);
    s.toneSeconds = settingInt(QStringLiteral("ToneSeconds"), s.toneSeconds);
    s.gapSeconds = settingInt(QStringLiteral("GapSeconds"), s.gapSeconds);
    s.drivePercent = settingInt(QStringLiteral("DrivePercent"), s.drivePercent);
    s.clamp();
    return s;
}

void FlexBeaconSettings::save() const
{
    setSetting(QStringLiteral("FrequencyMhz"), QString::number(frequencyMhz, 'f', 6));
    setSetting(QStringLiteral("Message"), message);
    setSetting(QStringLiteral("Wpm"), QString::number(wpm));
    setSetting(QStringLiteral("ToneSeconds"), QString::number(toneSeconds));
    setSetting(QStringLiteral("GapSeconds"), QString::number(gapSeconds));
    setSetting(QStringLiteral("DrivePercent"), QString::number(drivePercent));
}

void FlexBeaconSettings::clamp()
{
    frequencyMhz = std::clamp(frequencyMhz, kMinMhz, kMaxMhz);
    message = message.trimmed().toUpper();
    if (message.isEmpty()) { message = QStringLiteral("VVV DE W5BLF/B EL29GB"); }
    wpm = std::clamp(wpm, 5, kMaxWpm);
    toneSeconds = std::clamp(toneSeconds, 0, 30);
    gapSeconds = std::clamp(gapSeconds, 1, 120);
    drivePercent = std::clamp(drivePercent, 1, kMaxDrivePercent);
}

FlexBeaconController::FlexBeaconController(RadioModel& radio, QObject* parent)
    : QObject(parent)
    , m_radio(radio)
    , m_settings(FlexBeaconSettings::load())
{
    m_enabled = settingString(QStringLiteral("Enabled"), QStringLiteral("0")) == QLatin1String("1");
    if (m_enabled) {
        m_retryAtMs = nowMs() + kConnectSettleMs;
    }
    m_tick.setInterval(kTickMs);
    connect(&m_tick, &QTimer::timeout, this, &FlexBeaconController::tick);
    m_tick.start();

    connect(&m_radio.transmitModel(), &TransmitModel::transmittingChanged,
            this, &FlexBeaconController::onTransmittingChanged);
    connect(&m_radio, &RadioModel::connectionStateChanged, this, [this](bool connected) {
        if (connected) {
            m_retryAtMs = nowMs() + kConnectSettleMs;
            return;
        }
        // The radio dropped the beacon slice and pan with the session.
        m_panId.clear();
        m_receipt = {};
        m_sliceId = -1;
        m_savedValid = false;
        m_borrowedDivParentId = -1;
        m_tx.reset();
        ++m_setupGeneration;
        if (m_state != State::Hold) {
            setState(State::Off);
        }
    });
    connect(&m_radio, &RadioModel::sliceRemoved, this, [this](int id) {
        if (id != m_sliceId || m_state == State::Stopping) {
            return;
        }
        // Something else (a profile load) closed the beacon slice.
        qCInfo(lcMqtt) << "FlexBeacon: beacon slice closed elsewhere";
        stopKeying();
        m_sliceId = -1;
        m_receipt = {};
        m_savedValid = false;
        m_retryAtMs = nowMs() + kRetryMs / 2;
        if (m_state != State::Hold && m_state != State::Paused) {
            setState(State::Off);
        }
    });
}

FlexBeaconController::~FlexBeaconController() = default;

void FlexBeaconController::setMqttClient(MqttClient* client)
{
    m_mqtt = client;
}

void FlexBeaconController::handleMqttMessage(const QString& topic, const QByteArray& payload)
{
    if (topic == QLatin1String(kSetTopic)) {
        const QString word = QString::fromUtf8(payload).trimmed().toLower();
        if (word == QLatin1String("on")) {
            qCInfo(lcMqtt) << "FlexBeacon: turned ON from SOS";
            setEnabled(true);
        } else if (word == QLatin1String("off")) {
            qCInfo(lcMqtt) << "FlexBeacon: turned OFF from SOS";
            setEnabled(false);
        }
        return;
    }
    if (topic != QLatin1String(kStatTopic)) {
        return;
    }
    m_sosWord = QString::fromUtf8(payload).trimmed().toLower();
    m_sosAge.restart();
    emit changed();
}

bool FlexBeaconController::sosFresh() const
{
    return m_sosAge.isValid() && m_sosAge.elapsed() < kSosStaleMs;
}

bool FlexBeaconController::sosReady() const
{
    return sosFresh() && m_sosWord == QLatin1String("ready");
}

bool FlexBeaconController::sosBandCheck() const
{
    return sosFresh() && m_sosWord.startsWith(QLatin1String("pause"));
}

void FlexBeaconController::applySettings(const FlexBeaconSettings& settings)
{
    m_settings = settings;
    m_settings.clamp();
    m_settings.save();
    // A running beacon picks up the new frequency on its next start; the
    // simplest way to apply everything is to rebuild the slice.
    if (m_state == State::WaitSos || m_state == State::Keying || m_state == State::Tone
        || m_state == State::Gap) {
        teardown(State::Off);
    }
    emit changed();
}

void FlexBeaconController::setEnabled(bool on)
{
    m_enabled = on;
    setSetting(QStringLiteral("Enabled"), on ? QStringLiteral("1") : QStringLiteral("0"));
    m_holdUntilMs = 0;
    m_retryAtMs = 0;
    m_problem.clear();
    if (!on) {
        if (m_sliceId >= 0 || !m_panId.isEmpty() || m_state == State::Starting) {
            teardown(State::Off);
        } else {
            setState(State::Off);
        }
    } else if (m_state == State::Hold) {
        setState(State::Off);
    }
    publish(true);
    emit changed();
}

void FlexBeaconController::operatorTookOver()
{
    m_holdUntilMs = nowMs() + kHoldMs;
    if (m_sliceId >= 0 || !m_panId.isEmpty() || m_state == State::Starting) {
        teardown(State::Hold);
    } else {
        setState(State::Hold);
    }
    publish(true);
}

bool FlexBeaconController::blocksOperatorTransmit(const TxCoordinator::Request* request) const
{
    switch (m_state) {
    case State::Starting:
    case State::WaitSos:
    case State::Keying:
    case State::Tone:
    case State::Gap:
        break;
    default:
        return false;
    }
    if (request && m_tx && m_tx->ownsRequest(*request)) {
        return false;
    }
    return true;
}

int FlexBeaconController::holdMinutesLeft() const
{
    if (m_state != State::Hold) {
        return 0;
    }
    const qint64 left = std::max<qint64>(0, m_holdUntilMs - nowMs());
    return static_cast<int>((left + 59999) / 60000);
}

QString FlexBeaconController::statusText() const
{
    QString text;
    switch (m_state) {
    case State::Off:
        text = m_enabled ? tr("Waiting to start") : tr("Off");
        break;
    case State::Hold: text = tr("Off after PTT - back in %1 min").arg(holdMinutesLeft()); break;
    case State::Paused: text = tr("Paused for band check"); break;
    case State::Starting: text = tr("Opening the beacon slice"); break;
    case State::WaitSos:
        if (!m_mqtt) {
            text = tr("Waiting for SOS (MQTT not set up)");
        } else if (!sosFresh()) {
            text = tr("Waiting for SOS (no answer)");
        } else {
            text = tr("Waiting for SOS: %1").arg(m_sosWord);
        }
        break;
    case State::Keying: text = tr("Running - sending message"); break;
    case State::Tone: text = tr("Running - long tone"); break;
    case State::Gap: text = tr("Running"); break;
    case State::Stopping: text = tr("Putting the radio back"); break;
    }
    if (!m_problem.isEmpty()) {
        text += QStringLiteral(" (") + m_problem + QLatin1Char(')');
    }
    return text;
}

QString FlexBeaconController::shortStatus() const
{
    switch (m_state) {
    case State::Off: return m_enabled ? tr("BCN WAIT") : tr("BCN OFF");
    case State::Hold: return tr("BCN %1m").arg(holdMinutesLeft());
    case State::Paused: return tr("BCN PAUSE");
    case State::Starting:
    case State::WaitSos: return tr("BCN WAIT");
    case State::Keying:
    case State::Tone:
    case State::Gap: return tr("BCN ON");
    case State::Stopping: return tr("BCN ...");
    }
    return tr("BCN");
}

void FlexBeaconController::setState(State state)
{
    if (m_state == state) {
        return;
    }
    m_state = state;
    m_phaseAge.restart();
    publish(true);
    emit changed();
}

QString FlexBeaconController::publishWord() const
{
    switch (m_state) {
    case State::Hold: return QStringLiteral("hold:%1").arg(holdMinutesLeft());
    case State::Paused: return QStringLiteral("paused");
    case State::Starting:
    case State::WaitSos: return QStringLiteral("request");
    case State::Keying:
    case State::Tone:
    case State::Gap: return QStringLiteral("running");
    case State::Off:
    case State::Stopping: break;
    }
    return QStringLiteral("off");
}

void FlexBeaconController::publish(bool force)
{
#ifdef HAVE_MQTT
    if (!m_mqtt || !m_mqtt->isConnected()) {
        return;
    }
    const QString word = publishWord();
    if (!force && word == m_lastPublished && m_publishAge.isValid()
        && m_publishAge.elapsed() < kRepublishMs) {
        return;
    }
    m_mqtt->publish(QString::fromLatin1(kCmdTopic), word.toUtf8());
    m_lastPublished = word;
    m_publishAge.restart();
#else
    Q_UNUSED(force);
#endif
}

SliceModel* FlexBeaconController::beaconSlice() const
{
    return m_sliceId >= 0 ? m_radio.slice(m_sliceId) : nullptr;
}

void FlexBeaconController::tick()
{
    publish(false);
    const qint64 now = nowMs();

    if (m_state == State::Hold) {
        if (now < m_holdUntilMs) {
            emit changed();   // minutes-left readout
            return;
        }
        setState(State::Off);
    }
    if (m_state == State::Stopping) {
        return;
    }
    if (!m_enabled) {
        if (m_state != State::Off) {
            teardown(State::Off);
        }
        return;
    }
    if (sosBandCheck()) {
        if (m_sliceId >= 0 || !m_panId.isEmpty() || m_state == State::Starting) {
            teardown(State::Paused);
        } else {
            setState(State::Paused);
        }
        return;
    }

    switch (m_state) {
    case State::Off:
    case State::Paused:
        // The beacon slice belongs to the FlexRadio; another radio has none to give.
        if (m_radio.isConnected() && m_radio.usesFlexCommandPlane() && now >= m_retryAtMs) {
            startSetup();
        }
        return;
    case State::Starting:
        if (m_phaseAge.elapsed() > kStartTimeoutMs) {
            m_problem = tr("beacon slice could not be opened");
            m_retryAtMs = now + kRetryMs;
            teardown(State::Off);
        }
        return;
    case State::WaitSos:
        if (sosReady() && now >= m_retryAtMs) {
            beginKeying();
        }
        return;
    default:
        break;
    }

    // Keying, Tone or Gap from here on.
    SliceModel* slice = beaconSlice();
    if (!slice || !slice->isTxSlice()) {
        // TX moved off the beacon slice: the operator took the transmitter.
        operatorTookOver();
        return;
    }
    if (!sosReady()) {
        stopKeying();
        setState(State::WaitSos);
        return;
    }

    const TransmitModel& txm = m_radio.transmitModel();
    switch (m_state) {
    case State::Keying: {
        const bool tx = txm.isTransmitting();
        if (tx) {
            m_sawTx = true;
            m_quietAge.restart();
        }
        if (!m_sawTx && m_phaseAge.elapsed() > kCwNoStartMs) {
            m_problem = tr("radio did not send the CW");
            stopKeying();
            m_retryAtMs = now + 10000;
            setState(State::WaitSos);
            return;
        }
        const bool quiet = m_sawTx && !tx && m_quietAge.isValid()
            && m_quietAge.elapsed() >= kCwQuietDoneMs;
        if (quiet || m_phaseAge.elapsed() > m_phaseLimitMs) {
            m_problem.clear();
            if (m_settings.toneSeconds > 0) {
                beginTone();
            } else {
                beginGap();
            }
        }
        return;
    }
    case State::Tone:
        if (m_phaseAge.elapsed() >= m_settings.toneSeconds * 1000LL) {
            m_ownKeyChange = true;
            if (m_tx) { m_tx->current(TxController::Activity::Tune).stop(); }
            m_ownKeyChange = false;
            beginGap();
        }
        return;
    case State::Gap:
        if (m_phaseAge.elapsed() >= m_settings.gapSeconds * 1000LL) {
            beginKeying();
        }
        return;
    default:
        return;
    }
}

void FlexBeaconController::startSetup()
{
    if (!m_radio.isConnected()) {
        return;
    }
    m_problem.clear();
    m_prevTxSliceId = -1;
    for (SliceModel* s : m_radio.slices()) {
        if (s && s->isTxSlice()) {
            m_prevTxSliceId = s->sliceId();
            break;
        }
    }
    ++m_setupGeneration;
    setState(State::Starting);
    // FLEX-8600: 4 slices. The 2m SSB diversity profile uses all of them, so
    // borrow the second diversity pair and give it back when the beacon stops.
    const int maxSlices = m_radio.maxSlices();
    if (maxSlices > 0 && m_radio.slices().size() >= maxSlices && m_borrowedDivParentId < 0) {
        if (!borrowDiversityPair()) {
            m_problem = tr("no free slice");
            m_retryAtMs = nowMs() + kRetryMs;
            setState(State::Off);
            return;
        }
        const quint64 generation = m_setupGeneration;
        QTimer::singleShot(2000, this, [this, generation] {
            if (generation == m_setupGeneration && m_state == State::Starting) {
                createBeaconPan();
            }
        });
        return;
    }
    createBeaconPan();
}

void FlexBeaconController::createBeaconPan()
{
    const quint64 generation = m_setupGeneration;
    const QPointer<FlexBeaconController> self(this);
    const ReceiveDispatch dispatched = m_radio.requestPanCreation(this,
        [self, generation](const RadioControlReply& reply, PanadapterModel* pan) {
            if (!self || generation != self->m_setupGeneration) { return; }
            if (reply.kind != RadioControlReply::Kind::Accepted || !pan) {
                self->m_problem = tr("no free panadapter");
                self->m_retryAtMs = nowMs() + kRetryMs;
                self->returnDiversityPair();
                self->setState(State::Off);
                return;
            }
            self->onPanCreated(pan->panId());
        });
    if (dispatched == ReceiveDispatch::Unsupported) {
        m_problem = tr("this radio cannot open a panadapter");
        m_retryAtMs = nowMs() + kRetryMs;
        returnDiversityPair();
        setState(State::Off);
    }
}

bool FlexBeaconController::borrowDiversityPair()
{
    SliceModel* pick = nullptr;
    for (SliceModel* s : m_radio.slices()) {
        if (!s || !s->diversity() || s->isDiversityChild() || s->isTxSlice()) {
            continue;
        }
        if (!pick || s->sliceId() > pick->sliceId()) {
            pick = s;   // highest letter = the second pair (C/D), never A/B
        }
    }
    if (!pick) {
        return false;
    }
    m_borrowedDivParentId = pick->sliceId();
    m_borrowedEscEnabled = pick->escEnabled();
    m_borrowedEscGain = pick->escGain();
    m_borrowedEscPhase = pick->escPhaseShift();
    qCInfo(lcMqtt) << "FlexBeacon: borrowing diversity pair on slice" << m_borrowedDivParentId;
    pick->setDiversity(false);
    return true;
}

void FlexBeaconController::returnDiversityPair()
{
    const int id = m_borrowedDivParentId;
    m_borrowedDivParentId = -1;
    if (id < 0) {
        return;
    }
    SliceModel* parent = m_radio.slice(id);
    if (!parent) {
        return;   // closed elsewhere (a profile load); nothing to give back
    }
    qCInfo(lcMqtt) << "FlexBeacon: giving back diversity pair on slice" << id;
    parent->setDiversity(true);
    const bool esc = m_borrowedEscEnabled;
    const float gain = m_borrowedEscGain;
    const float phase = m_borrowedEscPhase;
    QTimer::singleShot(2000, this, [this, id, esc, gain, phase] {
        if (SliceModel* p = m_radio.slice(id)) {
            p->setEscGain(gain);
            p->setEscPhaseShift(phase);
            p->setEscEnabled(esc);
        }
    });
}

void FlexBeaconController::onPanCreated(const QString& panId)
{
    m_panId = panId;
    // The radio can bring a new panadapter up with slices already on it (it
    // restores the last closed pan). Give it a moment, then use one of those
    // rather than asking for another slice the radio may not have.
    const quint64 generation = m_setupGeneration;
    QTimer::singleShot(1200, this, [this, generation] {
        if (generation == m_setupGeneration && m_state == State::Starting) {
            adoptOrCreateSlice();
        }
    });
}

void FlexBeaconController::adoptOrCreateSlice()
{
    QList<SliceModel*> onPan;
    for (SliceModel* s : m_radio.slices()) {
        if (s && s->panId() == m_panId) {
            onPan.append(s);
        }
    }
    if (!onPan.isEmpty()) {
        std::sort(onPan.begin(), onPan.end(),
                  [](SliceModel* a, SliceModel* b) { return a->sliceId() < b->sliceId(); });
        // Keep the lowest slice that is not a diversity child. Any diversity
        // pair the radio restored on this pan is broken up first (the child
        // closes with it), then every other slice on the pan is closed.
        SliceModel* keep = nullptr;
        for (SliceModel* s : onPan) {
            if (!s->isDiversityChild()) { keep = s; break; }
        }
        if (!keep) { keep = onPan.first(); }
        for (SliceModel* s : onPan) {
            if (s->diversity() && !s->isDiversityChild()) {
                qCInfo(lcMqtt) << "FlexBeacon: diversity off on restored slice" << s->sliceId();
                s->setDiversity(false);
            }
        }
        for (SliceModel* extra : onPan) {
            if (extra == keep || extra->isDiversityChild()) { continue; }
            qCInfo(lcMqtt) << "FlexBeacon: closing extra slice" << extra->sliceId() << "on the beacon pan";
            m_radio.removeSlice(extra->sliceId());
        }
        qCInfo(lcMqtt) << "FlexBeacon: using slice" << keep->sliceId() << "that came with the pan";
        m_receipt = {};
        useBeaconSlice(keep);
        return;
    }
    const QString panId = m_panId;
    SliceCreateRequest request;
    request.panId = panId;
    request.frequencyHz = m_settings.frequencyMhz * 1.0e6;
    request.mode = QStringLiteral("CW");
    request.rxAntenna = kBeaconAntenna;
    const quint64 generation = m_setupGeneration;
    const QPointer<FlexBeaconController> self(this);
    m_radio.createSlice(request, this, [self, generation](const SliceCreationResult& result) {
        if (!self) { return; }
        if (generation != self->m_setupGeneration) {
            if (result.created.valid()) { self->m_radio.removeCreatedSlice(result.created); }
            return;
        }
        self->onSliceCreated(result);
    }, false);
}

void FlexBeaconController::onSliceCreated(const SliceCreationResult& result)
{
    if (result.result.kind != RadioControlReply::Kind::Accepted || !result.created.valid()) {
        m_problem = tr("no free slice");
        m_retryAtMs = nowMs() + kRetryMs;
        teardown(State::Off);
        return;
    }
    SliceModel* slice = m_radio.resolveCreatedSlice(result.created);
    if (!slice) {
        m_problem = tr("beacon slice vanished");
        m_retryAtMs = nowMs() + kRetryMs;
        teardown(State::Off);
        return;
    }
    m_receipt = result.created;
    useBeaconSlice(slice);
}

void FlexBeaconController::useBeaconSlice(SliceModel* slice)
{
    m_sliceId = slice->sliceId();
    if (slice->diversity()) {
        slice->setDiversity(false);   // the beacon is never part of a diversity pair
    }
    connect(slice, &SliceModel::txSliceChanged, this, [this](bool tx) {
        if (tx || m_ownKeyChange) { return; }
        if (m_state == State::WaitSos || m_state == State::Keying
            || m_state == State::Tone || m_state == State::Gap) {
            operatorTookOver();
        }
    });
    slice->setMode(QStringLiteral("CW"));
    slice->setRxAntenna(kBeaconAntenna);
    slice->setTxAntenna(kBeaconAntenna);
    slice->tuneAndRecenter(m_settings.frequencyMhz);
    m_ownKeyChange = true;
    slice->setTxSlice(true);
    m_ownKeyChange = false;
    const quint64 generation = m_setupGeneration;
    QTimer::singleShot(1200, this, [this, generation] {
        if (generation == m_setupGeneration && m_state == State::Starting) {
            finishSetup();
        }
    });
}

void FlexBeaconController::finishSetup()
{
    SliceModel* slice = beaconSlice();
    if (!slice || !slice->isTxSlice()) {
        m_problem = tr("could not make the beacon slice the TX slice");
        m_retryAtMs = nowMs() + kRetryMs;
        teardown(State::Off);
        return;
    }
    // The radio keeps power per TX band, so these are saved from the beacon's
    // band (XVTB) and put back before TX moves away again.
    TransmitModel& txm = m_radio.transmitModel();
    m_savedRfPower = txm.rfPower();
    m_savedTunePower = txm.tunePower();
    m_savedBreakIn = txm.cwBreakIn();
    m_savedWpm = m_radio.cwxModel().speed();
    m_savedSidetone = txm.cwSidetone();
    m_savedSidetoneGain = txm.monGainCw();
    m_savedValid = true;
    txm.setRfPower(m_settings.drivePercent);
    txm.setTunePower(m_settings.drivePercent);
    txm.setCwBreakIn(true);
    // Beacon sidetone silent in the shack; put back when the beacon stops.
    txm.setMonGainCw(0);
    txm.setCwSidetone(false);
    m_radio.cwxModel().setSpeed(m_settings.wpm);
    m_retryAtMs = 0;
    setState(State::WaitSos);
}

void FlexBeaconController::beginKeying()
{
    if (!m_tx || !m_tx->valid()) {
        m_tx = std::make_shared<TxController>(&m_radio);
    }
    const TxController::Input input = m_tx->capture(TxController::Activity::Cwx);
    m_sawTx = false;
    m_quietAge.invalidate();
    // PARIS timing: about 12 dit units per character on average.
    const qint64 ditMs = 1200 / std::max(1, m_settings.wpm);
    m_phaseLimitMs = static_cast<qint64>(m_settings.message.size()) * 12 * ditMs * 2 + 5000;
    m_ownKeyChange = true;
    const bool sent = input.send(m_settings.message + QLatin1Char(' '));
    m_ownKeyChange = false;
    if (!sent) {
        m_problem = tr("CW send refused");
        m_retryAtMs = nowMs() + 10000;
        setState(State::WaitSos);
        return;
    }
    setState(State::Keying);
    m_phaseAge.restart();
}

void FlexBeaconController::beginTone()
{
    if (!m_tx || !m_tx->valid()) {
        beginGap();
        return;
    }
    m_ownKeyChange = true;
    const bool started = m_tx->capture(TxController::Activity::Tune).start();
    m_ownKeyChange = false;
    if (!started) {
        m_problem = tr("long tone refused");
        beginGap();
        return;
    }
    setState(State::Tone);
    m_phaseAge.restart();
}

void FlexBeaconController::beginGap()
{
    setState(State::Gap);
    m_phaseAge.restart();
}

void FlexBeaconController::stopKeying()
{
    if (!m_tx) {
        return;
    }
    m_ownKeyChange = true;
    m_tx->current(TxController::Activity::Tune).stop();
    m_tx->current(TxController::Activity::Cwx).abort();
    m_ownKeyChange = false;
}

void FlexBeaconController::onTransmittingChanged(bool tx)
{
    if (!tx || m_ownKeyChange) {
        return;
    }
    if (m_state == State::Hold) {
        // "30 minutes after the last PTT": every transmission restarts it.
        m_holdUntilMs = nowMs() + kHoldMs;
        publish(true);
        emit changed();
        return;
    }
    // Keying while the beacon is idle on its slice is not the beacon: a mic
    // or footswitch PTT at the radio, or another client.
    if (m_state == State::WaitSos || m_state == State::Gap) {
        qCInfo(lcMqtt) << "FlexBeacon: transmit seen outside the beacon - operator took over";
        operatorTookOver();
    }
}

void FlexBeaconController::teardown(State after)
{
    ++m_setupGeneration;
    setState(State::Stopping);
    stopKeying();
    SliceModel* slice = beaconSlice();
    if (m_savedValid && slice && slice->isTxSlice()) {
        TransmitModel& txm = m_radio.transmitModel();
        txm.setRfPower(m_savedRfPower);
        txm.setTunePower(m_savedTunePower);
        txm.setCwBreakIn(m_savedBreakIn);
        txm.setMonGainCw(m_savedSidetoneGain);
        txm.setCwSidetone(m_savedSidetone);
        m_radio.cwxModel().setSpeed(m_savedWpm);
    }
    m_savedValid = false;
    if (slice && slice->isTxSlice()) {
        if (SliceModel* prev = m_prevTxSliceId >= 0 ? m_radio.slice(m_prevTxSliceId) : nullptr) {
            if (prev != slice) {
                m_ownKeyChange = true;
                prev->setTxSlice(true);
                m_ownKeyChange = false;
            }
        }
    }
    QTimer::singleShot(800, this, [this, after] { finishTeardown(after); });
}

void FlexBeaconController::finishTeardown(State after)
{
    if (m_receipt.valid()) {
        m_radio.removeCreatedSlice(m_receipt);
    } else if (m_sliceId >= 0) {
        m_radio.removeSlice(m_sliceId);
    }
    const QString panId = m_panId;
    m_receipt = {};
    m_sliceId = -1;
    m_panId.clear();
    m_tx.reset();
    QTimer::singleShot(500, this, [this, panId] {
        if (!panId.isEmpty() && m_radio.panadapter(panId)) {
            m_radio.removePanadapter(panId);
        }
        // The beacon's slice is gone, so the radio has room for the child again.
        QTimer::singleShot(1000, this, [this] { returnDiversityPair(); });
    });
    setState(after);
}

} // namespace AetherSDR
