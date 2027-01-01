// SUB receiver of a radio whose CI-V cannot address it (IC-9700).
//
// The IC-7610 family addresses each receiver (25/26/29 <receiver>). The
// IC-9700 has no such prefix: every command acts on the SELECTED band. So SUB
// is worked in short visits: 07 D1 (select SUB), a few commands, 07 D0 (back
// to MAIN). While a visit runs the scheduler holds everything except transmit
// commands, because a MAIN write sent then would land on SUB.
//
// 07 B0 swaps the bands for everyone attached to the radio, its front panel
// included. It is sent only when the operator puts TX on SUB's band.
//
// Transmit is always MAIN. A visit never starts while keyed, tuning or waiting
// for a key state, and a transmit command that arrives during one returns the
// radio to MAIN ahead of itself.
//
// Measured on an IC-9700 (W5BLF, 1 Jan 2027): one visit takes about 19 ms,
// LAN LPCM stereo carries MAIN left and SUB right, and the one scope delivers
// the other band's first sweep about 17 ms after 27 12.
#include "core/backends/icom/IcomCivBackend.h"
#include "core/AppSettings.h"
#include "core/Resampler.h"

#include <QLoggingCategory>
#include <QTimer>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace AetherSDR::icom {

namespace {

Q_LOGGING_CATEGORY(lcIcomPan, "aether.icom.pan")
Q_LOGGING_CATEGORY(lcIcomScheduler, "aether.icom.scheduler")

constexpr int kSub = 1;
constexpr std::uint8_t kSelectMain = 0xd0;
constexpr std::uint8_t kSelectSub = 0xd1;
constexpr std::uint8_t kFnDualwatch = 0x59;
constexpr std::uint8_t kFnSatellite = 0x5a;
constexpr std::uint8_t kDataMode = 0x06;    // 1A 06
constexpr qint64 kReplyTimeoutMs = 250;
constexpr qint64 kPollIntervalMs = 300;      // while SUB is heard: its S-meter moves
constexpr qint64 kQuietPollIntervalMs = 1500; // squelched: only its dial can change
constexpr qint64 kHeardHoldMs = 1000;
constexpr qint64 kSteadyPollIntervalMs = 1000;
constexpr qint64 kSteadyOtherPollIntervalMs = 5000;
constexpr qint64 kMainTurnMs = 20;          // MAIN gets the bus between visits
constexpr qint64 kSettleAfterFaultMs = 500;
constexpr qint64 kOpenTimeoutMs = 6000;
constexpr qint64 kWatchPollMs = 2000;
constexpr qint64 kScopeTurnMs = 250;
constexpr qint64 kEdgeHoldMs = 1500;
constexpr int kMaxReturnTries = 12;
constexpr std::size_t kMaxJobsPerVisit = 4;
constexpr int kEdgeSlot = 4;
constexpr int kSubMeterIndex = 101;
constexpr std::uint8_t kSwapBands = 0xb0;
constexpr qint64 kSwapTimeoutMs = 2000;
constexpr std::uint8_t kScreenLevel = 0x19;     // 14 19, 0000-0255
constexpr int kDimmedScreen = 0;
// Kept in settings as well, so a program that dies while the screen is dimmed
// still puts it back the next time it meets the radio.
constexpr auto kScreenRestoreKey = "Ic9700ScreenRestore";

QByteArray asBytes(const std::vector<float>& bins)
{
    return QByteArray(reinterpret_cast<const char*>(bins.data()),
                      static_cast<qsizetype>(bins.size() * sizeof(float)));
}

}

bool IcomCivBackend::hasCompanionSub() const
{
    return m_model && profileFor(*m_model).companionSub;
}

bool IcomCivBackend::companionTransmitBusy() const
{
    return m_keyed || m_tuning || m_pendingPttIntent.has_value()
        || m_civScheduler.hasTransmitWriteQueued();
}

bool IcomCivBackend::receiversHoldSeparateBands() const
{
    return hasCompanionSub() && m_companion.open;
}

std::optional<int> IcomCivBackend::companionBandOf(std::uint64_t hz) const
{
    if (!m_model) { return std::nullopt; }
    const auto bands = bandsFor(*m_model);
    for (std::size_t i = 0; i < bands.size(); ++i) {
        if (hz >= static_cast<std::uint64_t>(bands[i].lowHz)
            && hz <= static_cast<std::uint64_t>(bands[i].highHz)) {
            return static_cast<int>(i);
        }
    }
    return std::nullopt;
}

bool IcomCivBackend::companionOwnsBand(std::uint64_t hz) const
{
    const auto band = companionBandOf(hz);
    return m_companion.open && band && band == companionBandOf(m_receivers[kSub].frequencyHz);
}

// ---------------------------------------------------------------- opening

bool IcomCivBackend::openCompanionSub()
{
    if (!m_session || !m_connected || m_civReported == 0 || m_civAmbiguous
        || m_standbyPhase != StandbyPhase::Idle || companionTransmitBusy()
        || m_companion.open || m_companion.opening || m_memoryRefreshActive) {
        return false;
    }
    if (m_companion.phase != CompanionPhase::Idle) { return false; }
    const int epoch = m_companion.epoch;
    const double gain = m_companion.gain;
    m_companion = {};
    m_companion.epoch = epoch + 1;
    m_companion.gain = gain;
    m_companion.opening = true;
    m_companion.openDeadlineMs = nowMs() + kOpenTimeoutMs;
    ReceiverState fresh;
    fresh.monitorPan = 50;
    fresh.scope = ScopeDecoder(m_scope.geometry());
    fresh.calibration = m_scopeCal;
    m_receivers[kSub] = std::move(fresh);
    m_receivers[0].visible = true;
    queueCompanionStateReads(IcomCivScheduler::Priority::Operator);
    pumpCiv(nowMs());
    return true;
}

void IcomCivBackend::queueCompanionStateReads(IcomCivScheduler::Priority priority)
{
    const auto address = m_session->civAddress();
    for (const std::uint8_t fn : {kFnSatellite, kFnDualwatch}) {
        const auto read = cmdReadFunction(address, fn);
        queueRead(read, semanticKey(read), priority);
    }
}

void IcomCivBackend::failCompanionOpen(const QString& why)
{
    const bool owned = m_companion.watchOwned;
    m_companion.opening = false;
    m_companion.watchOwned = false;
    m_companion.jobs.clear();
    abandonCompanionVisit(nowMs());
    if (owned) {
        sendUserCommand(cmdSetFunction(m_session->civAddress(), kFnDualwatch, 0));
    }
    emit configurationWarning(why);
}

void IcomCivBackend::handleCompanionState(const CivFrame& frame)
{
    if (!frame.hasSub || frame.data.size() != 1 || frame.data[0] > 1) { return; }
    const bool on = frame.data[0] != 0;
    if (frame.sub == kFnSatellite) {
        m_companion.satellite = on;
    } else if (frame.sub == kFnDualwatch) {
        m_companion.watch = on;
    } else {
        return;
    }
    if (m_companion.opening) {
        if (m_companion.satellite == true) {
            failCompanionOpen(tr("The IC-9700 is in Satellite mode. Turn Satellite mode off on the "
                                 "radio, then open the second panadapter."));
            return;
        }
        if (m_companion.satellite && m_companion.watch == false && !m_companion.watchRequested) {
            m_companion.watchRequested = true;
            m_companion.watchOwned = true;
            sendUserCommand(cmdSetFunction(m_session->civAddress(), kFnDualwatch, 1));
        }
        return;
    }
    if (m_companion.open && (m_companion.satellite == true || m_companion.watch == false)) {
        const bool satellite = m_companion.satellite == true;
        m_companion.watchOwned = false;
        closeCompanionSub();
        emit configurationWarning(satellite
            ? tr("The IC-9700 went into Satellite mode, so the second panadapter was closed.")
            : tr("Dual watch was turned off on the IC-9700, so the second panadapter was closed."));
    }
}

void IcomCivBackend::finishCompanionOpen()
{
    m_companion.opening = false;
    m_companion.open = true;
    ReceiverState& sub = m_receivers[kSub];
    sub.visible = true;
    sub.viewInitialized = true;
    sub.scopeMode = m_scopeReportedMode == ScopeMode::Fixed ? ScopeMode::Fixed : ScopeMode::ScrollF;
    sub.centerHz = static_cast<std::int64_t>(sub.frequencyHz);
    sub.spanHz = m_scopeSpanHz > 0 ? m_scopeSpanHz : 250'000;

    if (m_scopeSelector != 0) { onScopeSelectorChanged(0); }
    publishCapabilities();

    // The pan must exist before anything describes it, and before its slice.
    const QString id = QString::number(kSub);
    emit panCenterBandwidthChanged(id, sub.centerHz / 1e6, sub.spanHz * 2.0 / 1e6);
    emit panBandwidthLimitsChanged(id, 0.005, 1.0);
    emit panScopeModesChanged(id, {QStringLiteral("Center"), QStringLiteral("Scroll-F"),
                                   QStringLiteral("Fixed")});
    publishCompanionScopeMode();
    const double floor = sub.calibration.floorDbm - sub.calibration.referenceDb;
    emit panRangeChanged(id, floor - profileFor(*m_model).scopeFloorMarginDb,
                         floor + sub.calibration.spanDb);
    publishDualReceiverControls(kSub);

    SliceDelta slice;
    slice.inUse = true;
    slice.panId = id;
    slice.active = false;
    slice.txSlice = false;
    slice.audioGain = static_cast<int>(std::lround(m_companion.gain * 100.0));
    slice.audioPan = sub.monitorPan;
    slice.audioMute = sub.monitorMute;
    emit sliceChanged(kSub, slice);
    publishDualReceiver(kSub);
    SliceDelta main;
    main.audioPan = m_receivers[0].monitorPan;
    main.audioMute = m_receivers[0].monitorMute;
    main.txSlice = true;
    emit sliceChanged(0, main);

    MeterDef meter;
    meter.index = kSubMeterIndex;
    meter.source = QStringLiteral("SLC");
    meter.sourceIndex = kSub;
    meter.name = QStringLiteral("LEVEL");
    meter.unit = QStringLiteral("dBm");
    if (const MeterSpec* s = meterSpecFor(MeterId::SMeter)) {
        meter.low = s->low;
        meter.high = s->high;
    }
    emit meterDefined(meter);

    requestCompanionWindow(static_cast<double>(sub.centerHz), sub.spanHz * 2.0);
    if (sub.windowTarget) { writeCompanionWindow(/*selectMode=*/true); }
    m_companion.nextWatchMs = nowMs() + kWatchPollMs;
    syncRadioScreen();
    qCInfo(lcIcomPan) << "SUB receiver opened at" << sub.frequencyHz << "Hz";
}

bool IcomCivBackend::closeCompanionSub()
{
    if (!m_companion.open) { return false; }
    const bool turnOff = m_companion.watch != false;
    m_companion.open = false;
    m_companion.watchOwned = false;
    m_sweepPlayout = {};
    ++m_companion.epoch;
    m_companion.jobs.clear();
    m_companion.windowFlushScheduled = false;
    abandonCompanionVisit(nowMs());
    m_receivers[kSub] = ReceiverState{};
    m_dualFocus = 0;
    m_civScheduler.cancelQueued("sub.scope.edge");
    m_civScheduler.cancelQueued("sub.scope.mode");
    m_civScheduler.cancelQueued("sub.scope.edgewin");
    m_civScheduler.cancelQueued("sub.scope.band");
    SliceDelta main;
    main.active = true;
    emit sliceChanged(0, main);
    emit sliceRemoved(kSub);
    emit panRemoved(QString::number(kSub));
    emit meterRemoved(kSubMeterIndex);
    syncRadioScreen();
    if (m_session && m_connected) {
        queueWrite(buildFrameSub(m_session->civAddress(), cmd::kScope, scope::kMainSub,
                                 std::array<std::uint8_t, 1>{0}),
                   "sub.scope.band", IcomCivScheduler::Priority::Operator);
        if (turnOff) {
            // One band, as holding the radio's lower volume knob does.
            sendUserCommand(cmdSetFunction(m_session->civAddress(), kFnDualwatch, 0));
            m_companion.watch = false;
        }
        pumpCiv(nowMs());
    }
    publishCapabilities();
    return true;
}

// ---------------------------------------------------------------- visits

void IcomCivBackend::sendCompanionFrame(const std::vector<std::uint8_t>& frame, qint64 now)
{
    traceCiv(true, frame, false);
    m_companion.sentAtMs = now;
    m_session->sendCiv(frame);
}

void IcomCivBackend::submitCompanion(const std::string& key,
                                     std::vector<std::vector<std::uint8_t>> frames)
{
    if (!m_companion.open && !m_companion.opening) { return; }
    // Every older value still waiting goes, including one a cut-short visit put
    // back. Only a job on the wire now stays, and the new value follows it.
    std::erase_if(m_companion.jobs, [&key](const CompanionJob& job) {
        return job.key == key && !job.started;
    });
    m_companion.jobs.push_back({key, std::move(frames), false});
    pumpCiv(nowMs());
}

void IcomCivBackend::startCompanionVisit(qint64 now)
{
    const auto address = m_session->civAddress();
    m_companion.steps.clear();
    std::size_t taken = 0;
    for (auto& job : m_companion.jobs) {
        if (taken == kMaxJobsPerVisit) { break; }
        job.started = true;
        ++taken;
        for (const auto& frame : job.frames) { m_companion.steps.push_back(frame); }
    }
    if (now >= m_companion.nextPollMs) {
        m_companion.nextPollMs = now + (m_companion.opening || now < m_companion.heardUntilMs
                                            ? kPollIntervalMs : kQuietPollIntervalMs);
        if (m_companionSteady && !m_companion.opening) {
            m_companion.nextPollMs = now + (m_dualFocus == kSub ? kSteadyPollIntervalMs
                                                                : kSteadyOtherPollIntervalMs);
        }
        if (m_companion.opening) {
            m_companion.steps.push_back(cmdReadFrequency(address));
            m_companion.steps.push_back(cmdReadMode(address));
            m_companion.steps.push_back(buildFrameSub(address, cmd::kSetting, kDataMode));
        } else {
            m_companion.steps.push_back(cmdReadMeter(address, meter::kSMeter));
            m_companion.steps.push_back(cmdReadFrequency(address));
            const std::array<std::vector<std::uint8_t>, 11> turn{
                cmdReadMode(address),
                buildFrameSub(address, cmd::kSetting, kDataMode),
                cmdReadLevel(address, level::kSquelch),
                cmdReadLevel(address, level::kRf),
                cmdReadMode(address),
                cmdReadFunction(address, func::kPreamp),
                cmdReadFunction(address, func::kAgc),
                cmdReadFunction(address, func::kNoiseBlanker),
                cmdReadMode(address),
                cmdReadFunction(address, func::kNoiseReduce),
                cmdReadFunction(address, func::kAutoNotch),
            };
            m_companion.steps.push_back(turn[m_companion.pollTurn++ % turn.size()]);
        }
    }
    if (m_companion.steps.empty()) {
        m_companion.phase = CompanionPhase::Idle;
        return;
    }
    m_companion.phase = CompanionPhase::Selecting;
    m_companion.acksOwed = 1;
    sendCompanionFrame(buildFrameSub(address, cmd::kVfoControl, kSelectSub), now);
}

void IcomCivBackend::returnCompanionToMain(qint64 now)
{
    m_companion.phase = CompanionPhase::Returning;
    m_companion.returnTries = 1;
    ++m_companion.acksOwed;
    sendCompanionFrame(buildFrameSub(m_session->civAddress(), cmd::kVfoControl, kSelectMain), now);
}

// Stop early: unfinished jobs go back to the queue, the radio goes back to MAIN.
void IcomCivBackend::abandonCompanionVisit(qint64 now)
{
    m_companion.steps.clear();
    std::vector<std::string> newer;
    for (const auto& job : m_companion.jobs) {
        if (!job.started) { newer.push_back(job.key); }
    }
    std::erase_if(m_companion.jobs, [&newer](const CompanionJob& job) {
        return job.started && std::ranges::find(newer, job.key) != newer.end();
    });
    for (auto& job : m_companion.jobs) { job.started = false; }
    switch (m_companion.phase) {
    case CompanionPhase::Draining:
        m_companion.phase = CompanionPhase::Idle;
        break;
    case CompanionPhase::Selecting:
    case CompanionPhase::Working:
        if (m_session && m_connected) { returnCompanionToMain(now); }
        else { m_companion.phase = CompanionPhase::Idle; }
        break;
    case CompanionPhase::Idle:
    case CompanionPhase::Returning:
        break;
    }
}

// Returns true while the scheduler may dispatch transmit commands only.
bool IcomCivBackend::serviceCompanionSub(qint64 now)
{
    if (!hasCompanionSub() || !m_session || !m_connected) { return false; }
    CompanionSub& c = m_companion;
    if (c.opening && now >= c.openDeadlineMs) {
        c.openDeadlineMs = now + kOpenTimeoutMs;
        failCompanionOpen(tr("The IC-9700's SUB band did not answer, so the second panadapter was "
                             "not opened."));
    }
    if (c.swapDeadlineMs > 0 && now >= c.swapDeadlineMs) {
        c.swapDeadlineMs = 0;
        c.swapEvidence = 0;
        emit configurationWarning(tr("The IC-9700 did not confirm the band swap. Check the radio's screen "
                                     "before you transmit: the upper band is the one it transmits on."));
    }
    const bool busy = companionTransmitBusy();
    switch (c.phase) {
    case CompanionPhase::Idle: {
        const bool ready = c.open || (c.opening && c.watch == true && c.satellite == false);
        if (!ready || busy || now < c.nextVisitMs || m_connectHydrating) { return false; }
        const std::uint64_t timeouts = m_civScheduler.stats().timeouts;
        if (timeouts != c.seenTimeouts) {
            // A late MAIN reply would be taken for SUB's.
            c.seenTimeouts = timeouts;
            c.nextVisitMs = now + kSettleAfterFaultMs;
            return false;
        }
        const bool pollDue = now >= c.nextPollMs && !m_civScheduler.isInteractiveQuiet(now)
            && !m_memoryRefreshActive;
        if (c.jobs.empty() && !pollDue && !(c.opening && now >= c.nextPollMs)) { return false; }
        c.phase = CompanionPhase::Draining;
        [[fallthrough]];
    }
    case CompanionPhase::Draining:
        if (busy) {
            c.phase = CompanionPhase::Idle;
            return false;
        }
        if (m_civScheduler.stats().inFlightCount > 0) { return true; }
        startCompanionVisit(now);
        return c.phase != CompanionPhase::Idle;
    case CompanionPhase::Selecting:
    case CompanionPhase::Working:
        if (busy) {
            abandonCompanionVisit(now);
        } else if (now - c.sentAtMs >= kReplyTimeoutMs) {
            ++c.faults;
            qCDebug(lcIcomScheduler) << "SUB visit timed out; returning to MAIN";
            abandonCompanionVisit(now);
            c.settle = true;
        }
        return true;
    case CompanionPhase::Returning:
        if (now - c.sentAtMs < kReplyTimeoutMs) { return true; }
        c.settle = true;
        if (++c.returnTries <= kMaxReturnTries) {
            c.acksOwed = 1;
            sendCompanionFrame(buildFrameSub(m_session->civAddress(), cmd::kVfoControl,
                                             kSelectMain), now);
            return true;
        }
        // The command link is gone; the session's own stall recovery owns it now.
        qCWarning(lcIcomScheduler) << "the radio did not confirm MAIN after a SUB visit";
        c.acksOwed = 0;
        finishCompanionVisit(now);
        return false;
    }
    return false;
}

void IcomCivBackend::finishCompanionVisit(qint64 now)
{
    CompanionSub& c = m_companion;
    c.phase = CompanionPhase::Idle;
    c.nextVisitMs = now + (std::exchange(c.settle, false) ? kSettleAfterFaultMs : kMainTurnMs);
    std::erase_if(c.jobs, [](const CompanionJob& job) { return job.started; });
}

// True when the frame belonged to a visit and the normal path must not see it.
bool IcomCivBackend::handleCompanionVisitFrame(const CivFrame& frame)
{
    CompanionSub& c = m_companion;
    if (c.phase == CompanionPhase::Idle || c.phase == CompanionPhase::Draining) { return false; }
    if (frame.to == kBroadcastAddress || frame.from == kControllerAddress
        || frame.cmd == cmd::kScope || frame.cmd == cmd::kReadId
        || (frame.cmd == cmd::kControl && frame.hasSub)) {
        return false; // not addressed by the selected band
    }
    const qint64 now = nowMs();
    const bool generic = frame.isOk() || frame.isNg();
    if (generic) {
        if (c.acksOwed == 0) { return false; } // a transmit command's own reply
        --c.acksOwed;
    }
    ++m_framesObserved;
    m_lastInboundCivAtMs = now;
    {
        std::vector<std::uint8_t> flat{frame.cmd};
        if (frame.hasSub) { flat.push_back(frame.sub); }
        flat.insert(flat.end(), frame.data.begin(), frame.data.end());
        traceCiv(false, flat, false);
    }
    const auto next = [this, &c, now] {
        if (c.steps.empty()) {
            returnCompanionToMain(now);
            return;
        }
        c.phase = CompanionPhase::Working;
        c.current = std::move(c.steps.front());
        c.steps.pop_front();
        // FB for a write, FA for a refused read: each step owes at most one.
        c.acksOwed = 1;
        sendCompanionFrame(c.current, now);
    };
    switch (c.phase) {
    case CompanionPhase::Selecting:
        if (!generic) { return true; }
        if (frame.isNg()) {
            // SUB cannot be selected: dual watch went off.
            c.steps.clear();
            returnCompanionToMain(now);
            queueCompanionStateReads(IcomCivScheduler::Priority::Operator);
            return true;
        }
        next();
        return true;
    case CompanionPhase::Working: {
        const auto sent = parseFrame(c.current);
        if (generic) {
            if (frame.isNg() && sent) { companionRefused(*sent); }
            next();
            return true;
        }
        if (!sent || sent->cmd != frame.cmd || sent->hasSub != frame.hasSub
            || (sent->hasSub && sent->sub != frame.sub)) {
            return true;
        }
        c.acksOwed = 0;
        applyCompanionReply(frame);
        if (c.phase == CompanionPhase::Working) { next(); }
        return true;
    }
    case CompanionPhase::Returning:
        if (!generic && c.acksOwed > 1) { --c.acksOwed; } // the read cut short by this return
        if (generic && c.acksOwed == 0) {
            finishCompanionVisit(now);
            const bool complete = m_receivers[kSub].frequencyHz != 0 && m_receivers[kSub].modeKnown;
            if (c.opening && complete) { finishCompanionOpen(); }
            pumpCiv(now);
        }
        return true;
    case CompanionPhase::Idle:
    case CompanionPhase::Draining:
        break;
    }
    return false;
}

void IcomCivBackend::companionRefused(const CivFrame& sent)
{
    if (sent.cmd == cmd::kSetFreq) {
        m_receivers[kSub].commandedFrequencyHz.reset();
        publishDualReceiver(kSub);
        emit configurationWarning(tr("The IC-9700 refused that SUB frequency. It is still on %1 MHz.")
                                      .arg(m_receivers[kSub].frequencyHz / 1e6, 0, 'f', 6));
    } else if (sent.cmd == cmd::kSetMode) {
        publishDualReceiver(kSub);
    }
}

// MAIN read back in SUB's band, or the other way around, is either a reply
// from the wrong side of a visit or the operator swapping the bands on the
// radio. Two in a row settle it as a swap.
bool IcomCivBackend::companionRejectsMainFrequency(std::uint64_t hz)
{
    if (!m_companion.open || !companionOwnsBand(hz)) {
        if (m_companion.open) { m_companion.swapEvidence = 0; }
        return false;
    }
    if (++m_companion.swapEvidence >= 2) {
        m_companion.swapEvidence = 0;
        m_receivers[kSub].frequencyHz = 0;
        m_receivers[kSub].windowTarget.reset();
        m_companion.nextPollMs = 0;
        m_companion.swapDeadlineMs = 0;
        queueMainStateAfterSwap();
        return false;
    }
    const auto read = cmdReadFrequency(m_session->civAddress());
    queueRead(read, semanticKey(read), IcomCivScheduler::Priority::Operator);
    return true;
}

// Sent once and never repeated: a second one would swap the bands back.
ReceiveDispatch IcomCivBackend::swapCompanionBands()
{
    if (!m_session || !m_connected || m_standbyPhase != StandbyPhase::Idle) {
        return ReceiveDispatch::Unsupported;
    }
    if (m_companion.swapDeadlineMs > 0) { return ReceiveDispatch::LocalOnly; }
    if (companionTransmitBusy() || m_memoryRefreshActive || m_companion.satellite == true) {
        emit configurationWarning(companionTransmitBusy()
            ? tr("The transmit band can't change while the radio is transmitting.")
            : tr("The radio is busy, so the transmit band was not changed. Try again in a moment."));
        return ReceiveDispatch::Unsupported;
    }
    // What still waits for either band would land on the other one.
    m_companion.jobs.clear();
    m_receivers[kSub].commandedFrequencyHz.reset();
    m_companion.swapEvidence = 0;
    m_companion.swapDeadlineMs = nowMs() + kSwapTimeoutMs;
    const auto address = m_session->civAddress();
    qCInfo(lcIcomPan) << "swapping MAIN and SUB so that TX is on" << m_receivers[kSub].frequencyHz << "Hz";
    queueWrite(buildFrameSub(address, cmd::kVfoControl, kSwapBands), "main.sub.swap",
               IcomCivScheduler::Priority::Operator);
    const auto read = cmdReadFrequency(address);
    queueRead(read, semanticKey(read), IcomCivScheduler::Priority::Operator);
    // The band that was clicked becomes MAIN, so that is where the focus goes.
    setActiveSlice(0);
    pumpCiv(nowMs());
    return ReceiveDispatch::Dispatched;
}

// MAIN is another band now, with its own mode, squelch, power and repeater
// settings. The polls would get to them in a few seconds; these come first.
void IcomCivBackend::queueMainStateAfterSwap()
{
    const auto address = m_session->civAddress();
    for (const auto& read : {cmdReadMode(address), cmdReadVfoMode(address),
                             cmdReadRepeaterOffsetDirection(address), cmdReadRepeaterOffset(address),
                             cmdReadRepeaterAccess(address),
                             cmdReadLevel(address, level::kRfPower), cmdReadLevel(address, level::kSquelch),
                             cmdReadLevel(address, level::kRf)}) {
        queueRead(read, semanticKey(read), IcomCivScheduler::Priority::Control);
    }
}

void IcomCivBackend::applyCompanionReply(const CivFrame& frame)
{
    ReceiverState& sub = m_receivers[kSub];
    const bool live = m_companion.open;
    const QString pan = QString::number(kSub);
    SliceDelta delta;
    switch (frame.cmd) {
    case cmd::kReadFreq: {
        const auto hz = decodeFreq(frame.data);
        if (!hz || *hz == 0) { return; }
        const auto band = companionBandOf(*hz);
        if (!band || (m_frequencyHz != 0 && band == companionBandOf(m_frequencyHz))) {
            const auto read = cmdReadFrequency(m_session->civAddress());
            queueRead(read, semanticKey(read), IcomCivScheduler::Priority::Operator);
            return;
        }
        const std::uint64_t previous = std::exchange(sub.frequencyHz, *hz);
        const bool commanded = sub.commandedFrequencyHz == *hz;
        if (commanded) { sub.commandedFrequencyHz.reset(); }
        if (!live || previous == *hz) { return; }
        publishDualReceiver(kSub);
        if (companionBandOf(previous) != band) {
            sub.centerHz = 0;
            publishDualReceiverControls(kSub);
        }
        followCompanionVfo(previous, commanded);
        return;
    }
    case cmd::kReadMode: {
        if (frame.data.empty()
            || modeToNeutral(static_cast<CivMode>(frame.data[0]), false).empty()) { return; }
        const auto mode = static_cast<CivMode>(frame.data[0]);
        const int filter = frame.data.size() >= 2 && frame.data[1] >= 1 && frame.data[1] <= 3
            ? frame.data[1] : sub.filter;
        const bool changed = !sub.modeKnown || sub.mode != mode || sub.filter != filter;
        sub.mode = mode;
        sub.filter = filter;
        sub.modeKnown = true;
        if (live && changed) {
            publishCapabilities();
            publishDualReceiver(kSub);
        }
        return;
    }
    case cmd::kSetting: {
        if (!frame.hasSub || frame.sub != kDataMode || frame.data.empty()) { return; }
        const std::uint8_t data = frame.data[0] != 0 ? 1 : 0;
        if (sub.data != data) {
            sub.data = data;
            if (live) { publishDualReceiver(kSub); }
        }
        return;
    }
    case cmd::kMeter: {
        const auto raw = decodeLevel(frame.data);
        if (!live || !frame.hasSub || frame.sub != meter::kSMeter || !raw) { return; }
        emit meterUpdate(QStringLiteral("SLC1:LEVEL"),
            meterValue(MeterId::SMeter, *raw, s9ReferenceFor(sub.frequencyHz),
                       profileFor(*m_model).meters.calibration));
        return;
    }
    case cmd::kLevel: {
        const auto raw = decodeLevel(frame.data);
        if (!live || !frame.hasSub || !raw) { return; }
        const int pct = levelRawToPercent(*raw);
        switch (frame.sub) {
        case level::kSquelch:
            sub.squelchPercent = pct;
            if (*raw > 0) { sub.squelchOnAtZero = false; }
            sub.squelchOn = *raw > 0 || sub.squelchOnAtZero;
            delta.squelchOn = sub.squelchOn;
            if (sub.squelchOn) { delta.squelchLevel = pct; }
            break;
        case level::kRf:
            sub.rfGainPercent = pct;
            emit panRfGainChanged(pan, pct);
            return;
        case level::kNrLevel: delta.nrLevel = nrRawToPercent(*raw); break;
        case level::kNbLevel: delta.nbLevel = pct; break;
        default: return;
        }
        emit sliceChanged(kSub, delta);
        return;
    }
    case cmd::kFunction: {
        if (!live || !frame.hasSub || frame.data.empty()) { return; }
        const int value = frame.data[0];
        switch (frame.sub) {
        case func::kPreamp:
            sub.preampStep = std::clamp(value, 0, 2);
            emit panPreampChanged(pan, sub.preampStep);
            return;
        case func::kAgc:
            if (value < 1 || value > 3) { return; }
            sub.agcMode = value == 1 ? QStringLiteral("fast")
                        : value == 3 ? QStringLiteral("slow") : QStringLiteral("med");
            delta.agcMode = sub.agcMode;
            break;
        case func::kNoiseBlanker: delta.nb = value != 0; break;
        case func::kNoiseReduce: delta.nr = value != 0; break;
        case func::kAutoNotch: delta.anf = value != 0; break;
        default: return;
        }
        emit sliceChanged(kSub, delta);
        return;
    }
    default:
        return;
    }
}

// ---------------------------------------------------------------- operator controls

void IcomCivBackend::setCompanionFrequency(double hz)
{
    if (!m_companion.open || !std::isfinite(hz) || hz <= 0.0) { return; }
    const auto wanted = static_cast<std::uint64_t>(std::llround(hz));
    const auto restore = [this] {
        QTimer::singleShot(0, this, [this] {
            if (m_companion.open && m_receivers[kSub].frequencyHz != 0) { publishDualReceiver(kSub); }
        });
    };
    if (!supportsFrequency(*m_model, wanted)) {
        emit configurationWarning(tr("The IC-9700 cannot tune %1 MHz.").arg(hz / 1e6, 0, 'f', 6));
        restore();
        return;
    }
    if (companionBandOf(wanted) == companionBandOf(m_frequencyHz)) {
        emit configurationWarning(tr("MAIN is already on that band, and the IC-9700 cannot put both "
                                     "receivers on the same band. Tune it on the MAIN panadapter."));
        restore();
        return;
    }
    m_receivers[kSub].commandedFrequencyHz = wanted;
    const auto address = m_session->civAddress();
    submitCompanion("freq", {cmdSetFrequency(address, wanted), cmdReadFrequency(address)});
}

void IcomCivBackend::setCompanionMode(CivMode mode, bool data, int filter)
{
    if (!m_companion.open) { return; }
    const auto address = m_session->civAddress();
    std::vector<std::vector<std::uint8_t>> frames{cmdSetMode(address, mode, filter)};
    const bool dataCapable = mode == CivMode::Lsb || mode == CivMode::Usb || mode == CivMode::Am
        || mode == CivMode::Fm;
    if (dataCapable) {
        const std::array<std::uint8_t, 2> value{static_cast<std::uint8_t>(data ? 1 : 0),
                                                static_cast<std::uint8_t>(data ? filter : 0)};
        frames.push_back(buildFrameSub(address, cmd::kSetting, kDataMode, value));
        frames.push_back(buildFrameSub(address, cmd::kSetting, kDataMode));
    }
    frames.push_back(cmdReadMode(address));
    submitCompanion("mode", std::move(frames));
}

void IcomCivBackend::setCompanionMode(const QString& neutral)
{
    bool data = false;
    const auto mode = modeFromNeutral(neutral.toStdString(), data);
    const auto modes = modeListFor(*m_model);
    if (!mode || std::ranges::find(modes, neutral.toStdString()) == modes.end()) {
        publishDualReceiver(kSub);
        return;
    }
    setCompanionMode(*mode, data, m_receivers[kSub].filter);
}

void IcomCivBackend::setCompanionFilter(int preset)
{
    const ReceiverState& sub = m_receivers[kSub];
    if (!sub.modeKnown || preset < 1 || preset > 3) { return; }
    setCompanionMode(sub.mode, sub.data != 0, preset);
}

void IcomCivBackend::setCompanionLevel(std::uint8_t which, int raw)
{
    const auto address = m_session->civAddress();
    submitCompanion("level." + std::to_string(which),
                    {cmdSetLevel(address, which, raw), cmdReadLevel(address, which)});
}

void IcomCivBackend::setCompanionFunction(std::uint8_t which, int value)
{
    const auto address = m_session->civAddress();
    submitCompanion("function." + std::to_string(which),
                    {cmdSetFunction(address, which, value), cmdReadFunction(address, which)});
}

ReceiveDispatch IcomCivBackend::requestCompanionAudio(int receiver, const SliceAudioRequest& request)
{
    if (!m_connected || !m_session || !request.valid() || receiver < 0 || receiver > 1
        || (receiver == kSub && !m_companion.open)) {
        return ReceiveDispatch::Unsupported;
    }
    SliceDelta delta;
    switch (request.field) {
    case SliceAudioRequest::Field::Gain:
        if (receiver == 0) {
            setSliceAudioGain(0, request.value);
            return ReceiveDispatch::Dispatched;
        }
        m_companion.gain = std::clamp(request.value, 0, 100) / 100.0;
        delta.audioGain = std::clamp(request.value, 0, 100);
        break;
    case SliceAudioRequest::Field::Mute:
        m_receivers[receiver].monitorMute = request.value != 0;
        delta.audioMute = request.value != 0;
        break;
    case SliceAudioRequest::Field::Pan:
        m_receivers[receiver].monitorPan = std::clamp(request.value, 0, 100);
        delta.audioPan = m_receivers[receiver].monitorPan;
        break;
    }
    emit sliceChanged(receiver, delta);
    return ReceiveDispatch::LocalOnly;
}

// ---------------------------------------------------------------- scope

void IcomCivBackend::publishCompanionScopeMode()
{
    const ReceiverState& sub = m_receivers[kSub];
    const QString id = QString::number(kSub);
    emit panScopeModeChanged(id, sub.scopeMode == ScopeMode::Centre ? 0
        : sub.scopeMode == ScopeMode::ScrollF ? 1 : sub.scopeMode == ScopeMode::Fixed ? 2 : -1);
    emit panZoomPlacementChanged(id, sub.scopeMode == ScopeMode::Centre
        ? PanZoomPlacement::FitAroundCenter : PanZoomPlacement::CenterAllocation);
    emit panViewHoldChanged(id, scopeModeHoldsView(sub.scopeMode));
}

// The radio has one scope. Each band gets it in turn while both are open.
void IcomCivBackend::turnCompanionScope(qint64 now)
{
    CompanionSub& c = m_companion;
    if (!c.open || companionTransmitBusy() || m_memoryRefreshActive || !m_scopeStarted) { return; }
    if (now >= c.nextWatchMs) {
        c.nextWatchMs = now + kWatchPollMs;
        queueCompanionStateReads(IcomCivScheduler::Priority::Control);
    }
    if (now < c.nextScopeTurnMs || m_civScheduler.hasQueuedOrInFlight("sub.scope.band")) { return; }
    c.nextScopeTurnMs = now + kScopeTurnMs;
    std::uint8_t band = c.scopeBand ^ 1;
    if (m_companionSteady) {
        // Stay on the active band, except to show SUB a window it asked for.
        band = m_receivers[kSub].windowTarget || m_receivers[kSub].scopeFrames == 0
            ? kSub : static_cast<std::uint8_t>(m_dualFocus);
        if (band == c.scopeBand && c.scopeBandSent) { return; }
    }
    c.scopeBand = band;
    c.scopeBandSent = true;
    // Count a band's sweeps from one of its turns to the next: the last ones of
    // a turn can arrive after the switch.
    if (SweepPlayout& play = m_sweepPlayout[band]; play.burst > 0) {
        play.lastBurst = std::exchange(play.burst, 0);
    }
    queueWrite(buildFrameSub(m_session->civAddress(), cmd::kScope, scope::kMainSub,
                             std::array<std::uint8_t, 1>{c.scopeBand}),
               "sub.scope.band", IcomCivScheduler::Priority::Control);
}

void IcomCivBackend::setSteadyRadioDisplay(bool steady)
{
    m_companionSteady = steady;
    syncRadioScreen();
    m_companion.nextScopeTurnMs = 0;
    m_companion.nextPollMs = 0;
}

void IcomCivBackend::setDimRadioScreen(bool dim)
{
    m_companionDimScreen = dim;
    syncRadioScreen();
}

// Dim: read what it is, then write. Restore: write back what was read.
void IcomCivBackend::syncRadioScreen()
{
    if (!hasCompanionSub() || !m_session || !m_connected) { return; }
    const auto address = m_session->civAddress();
    auto& settings = AppSettings::instance();
    const bool dim = m_companion.open && m_companionDimScreen && !m_companionSteady;
    if (dim) {
        if (m_radioScreenLevel) { return; }
        const auto read = cmdReadLevel(address, kScreenLevel);
        queueRead(read, semanticKey(read), IcomCivScheduler::Priority::Operator);
    } else {
        bool kept = false;
        const int level = m_radioScreenLevel ? *m_radioScreenLevel
            : settings.value(kScreenRestoreKey, "").toString().toInt(&kept);
        if (!m_radioScreenLevel && !kept) { return; }
        m_radioScreenLevel.reset();
        queueWrite(cmdSetLevel(address, kScreenLevel, level), "radio.screen",
                   IcomCivScheduler::Priority::Operator);
        settings.setValue(kScreenRestoreKey, "");
        settings.save();
    }
    pumpCiv(nowMs());
}

void IcomCivBackend::handleRadioScreenLevel(int raw)
{
    if (m_radioScreenLevel || !m_companion.open || !m_companionDimScreen || m_companionSteady) { return; }
    auto& settings = AppSettings::instance();
    if (raw <= kDimmedScreen) {
        // Already dark, perhaps from a run that ended badly.
        bool kept = false;
        const int before = settings.value(kScreenRestoreKey, "").toString().toInt(&kept);
        if (!kept) { return; }
        raw = before;
    }
    m_radioScreenLevel = raw;
    settings.setValue(kScreenRestoreKey, QString::number(raw));
    settings.save();
    queueWrite(cmdSetLevel(m_session->civAddress(), kScreenLevel, kDimmedScreen), "radio.screen",
               IcomCivScheduler::Priority::Operator);
}

void IcomCivBackend::publishSweep(int receiver, const QByteArray& bins, std::int64_t startHz,
                                  std::int64_t endHz, const SpectrumCoverage& coverage)
{
    SweepPlayout& play = m_sweepPlayout[receiver];
    const bool spread = m_companion.open && !m_companionSteady && !m_keyed && endHz > startHz
        && play.startHz == startHz && play.endHz == endHz;
    play.startHz = startHz;
    play.endHz = endHz;
    if (!spread) {
        // The view just moved (or is moving): older pictures would be in the wrong place.
        play.frames.clear();
        play.burst = 0;
        emit spectrumFrameReady(receiver, bins, coverage);
        return;
    }
    ++play.burst;
    play.frames.emplace_back(bins, coverage);
    playCompanionSweeps(nowMs());
}

void IcomCivBackend::playCompanionSweeps(qint64 now)
{
    for (int receiver = 0; receiver < 2; ++receiver) {
        SweepPlayout& play = m_sweepPlayout[receiver];
        if (play.frames.empty() || now < play.nextMs) { continue; }
        // A turn each way, shared among the sweeps one turn brings.
        const int count = std::clamp(std::max(play.lastBurst, 1), 1, 20);
        while (static_cast<int>(play.frames.size()) > count + 3) { play.frames.pop_front(); }
        const int behind = static_cast<int>(play.frames.size()) > count ? 2 : 1;
        play.nextMs = now + 2 * kScopeTurnMs / count / behind;
        const auto [bins, coverage] = std::move(play.frames.front());
        play.frames.pop_front();
        emit spectrumFrameReady(receiver, bins, coverage);
    }
}

// The sweep's own frequencies say which band it is. MAIN and SUB never share one.
bool IcomCivBackend::handleCompanionSweep(const ScopeFrame& sweep)
{
    if (!m_companion.open) { return false; }
    ReceiverState& sub = m_receivers[kSub];
    const auto band = companionBandOf(static_cast<std::uint64_t>(std::max<std::int64_t>(0, sweep.centreHz())));
    const bool mine = band ? band == companionBandOf(sub.frequencyHz) : sweep.selector == kSub;
    if (!mine) {
        // Neither band: a sweep left over from before a band change.
        return band && band != companionBandOf(m_frequencyHz);
    }
    if (sweep.bandwidthHz() <= 0) { return true; }
    const qint64 now = nowMs();
    if (sub.blankSweepUntilMs > now && !sweep.raw.empty()
        && std::ranges::all_of(sweep.raw, [](std::uint8_t v) { return v == 0; })) {
        sub.blankSweepUntilMs = 0;
        return true;
    }
    ++sub.scopeFrames;
    sub.lastScopeAtMs = now;
    if (sub.scopeMode != sweep.mode && !sub.windowTarget) {
        sub.scopeMode = sweep.mode;
        publishCompanionScopeMode();
    }
    const std::vector<float> bins = toDbm(sweep, m_scope.geometry(), m_scopeCal);
    if (sub.windowTarget) {
        const ScopeEdgeWindow t = *sub.windowTarget;
        const ScopeEdgeWindow onRadio =
            m_companion.overscan ? widenedScopeWindow(sub.windowRange, t) : t;
        const bool arrived = std::llabs(sweep.startHz - static_cast<std::int64_t>(onRadio.lowerHz)) <= 200
            && std::llabs(sweep.endHz - static_cast<std::int64_t>(onRadio.upperHz)) <= 200;
        if (!arrived && now < sub.windowHoldUntilMs) {
            publishSweep(kSub, asBytes(remapToWindow(bins, sweep.startHz, sweep.endHz,
                static_cast<std::int64_t>(t.lowerHz), static_cast<std::int64_t>(t.upperHz),
                static_cast<float>(m_scopeCal.floorDbm - m_scopeCal.referenceDb))));
            return true;
        }
        if (!arrived && m_companion.windowRetries < 2) {
            // SUB is on the radio's screen right now, so this time it takes.
            ++m_companion.windowRetries;
            qCInfo(lcIcomPan) << "SUB scope shows" << sweep.startHz << "-" << sweep.endHz
                              << "Hz instead; asking again";
            writeCompanionWindow(/*selectMode=*/true);
            return true;
        }
        m_companion.windowRetries = 0;
        m_companion.radioAndView.reset();
        if (arrived) { m_companion.radioAndView = std::pair{onRadio, t}; }
        sub.windowTarget.reset();
    }
    const ScopeEdgeWindow view = companionViewForSweep(sweep);
    const auto viewStartHz = static_cast<std::int64_t>(view.lowerHz);
    const auto viewEndHz = static_cast<std::int64_t>(view.upperHz);
    sub.centerHz = (viewStartHz + viewEndHz) / 2;
    sub.spanHz = (viewEndHz - viewStartHz) / 2;
    emit panCenterBandwidthChanged(QString::number(kSub), sub.centerHz / 1e6,
                                   static_cast<double>(viewEndHz - viewStartHz) / 1e6);
    if (viewStartHz > sweep.startHz || viewEndHz < sweep.endHz) {
        SpectrumCoverage wide{asBytes(bins), static_cast<double>(sweep.startHz) / 1e6,
                              static_cast<double>(sweep.endHz) / 1e6};
        wide.unsmoothed = true;
        publishSweep(kSub, asBytes(zoomToWindow(bins, sweep.startHz, sweep.endHz, viewStartHz, viewEndHz)),
                     viewStartHz, viewEndHz, wide);
        return true;
    }
    publishSweep(kSub, asBytes(bins), sweep.startHz, sweep.endHz);
    return true;
}

// The view behind a settled SUB sweep; see scopeViewForSweep for MAIN's.
ScopeEdgeWindow IcomCivBackend::companionViewForSweep(const ScopeFrame& sweep)
{
    const ScopeEdgeWindow radio{static_cast<std::uint64_t>(std::max<std::int64_t>(0, sweep.startHz)),
                                static_cast<std::uint64_t>(std::max<std::int64_t>(0, sweep.endHz))};
    auto& known = m_companion.radioAndView;
    if (!known || sweep.mode == ScopeMode::Centre || sweep.startHz < 0) {
        known.reset();
        return radio;
    }
    const auto [asked, view] = *known;
    const std::int64_t moved = sweep.startHz - static_cast<std::int64_t>(asked.lowerHz);
    const std::int64_t widthChange =
        sweep.bandwidthHz() - static_cast<std::int64_t>(asked.upperHz - asked.lowerHz);
    if (std::llabs(moved) <= 200 && std::llabs(widthChange) <= 200) { return view; }
    if (sweep.mode != ScopeMode::ScrollF || std::llabs(widthChange) > 200) {
        known.reset();
        return radio;
    }
    // SCROLL-F paged by itself: the view goes along.
    const auto shifted = [moved](std::uint64_t hz) {
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(hz) + moved);
    };
    known = std::pair{radio, ScopeEdgeWindow{shifted(view.lowerHz), shifted(view.upperHz)}};
    return known->second;
}

void IcomCivBackend::setCompanionOverscan(bool wanted)
{
    if (m_companion.overscan == wanted) { return; }
    m_companion.overscan = wanted;
    const ReceiverState& sub = m_receivers[kSub];
    if (sub.scopeMode == ScopeMode::Centre || (!sub.windowTarget && sub.spanHz <= 0)) { return; }
    const ScopeEdgeWindow view = sub.windowTarget.value_or(ScopeEdgeWindow{
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, sub.centerHz - sub.spanHz)),
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, sub.centerHz + sub.spanHz))});
    requestCompanionWindow((static_cast<double>(view.lowerHz) + view.upperHz) / 2.0,
                           static_cast<double>(view.upperHz - view.lowerHz));
}

void IcomCivBackend::requestCompanionWindow(double centreHz, double widthHz)
{
    ReceiverState& sub = m_receivers[kSub];
    if (!m_companion.open || !std::isfinite(centreHz) || !std::isfinite(widthHz) || widthHz <= 0) {
        return;
    }
    const std::uint64_t vfo = sub.commandedFrequencyHz.value_or(sub.frequencyHz);
    const auto range = scopeEdgeRangeAt(vfo);
    if (!range) { return; }
    const double width = std::clamp(widthHz, 5000.0, 1e6);
    if (sub.scopeMode == ScopeMode::ScrollF) {
        centreHz = scopeCentreHoldingVfo(centreHz, width, static_cast<double>(vfo),
            std::max(width * kScopeDragVfoMarginFraction, kScopeDragVfoMarginMinHz));
    }
    sub.windowTarget = clampScopeEdgeWindow(*range, centreHz, width);
    sub.windowRange = range->number;
    sub.windowHoldUntilMs = nowMs() + kEdgeHoldMs;
    emit panCenterBandwidthChanged(QString::number(kSub),
        (sub.windowTarget->lowerHz + sub.windowTarget->upperHz) / 2e6,
        static_cast<double>(sub.windowTarget->upperHz - sub.windowTarget->lowerHz) / 1e6);
    if (m_companion.windowFlushScheduled) { return; }
    m_companion.windowFlushScheduled = true;
    const int epoch = m_companion.epoch;
    const auto generation = m_sessionGeneration;
    const qint64 wait = std::max<qint64>(0, kScopeEdgeWriteIntervalMs - (nowMs() - sub.lastWindowWriteMs));
    QTimer::singleShot(static_cast<int>(wait), this, [this, epoch, generation] {
        if (epoch != m_companion.epoch || generation != m_sessionGeneration) { return; }
        m_companion.windowFlushScheduled = false;
        ReceiverState& state = m_receivers[kSub];
        if (!m_companion.open || !state.windowTarget || !m_session || !m_connected) { return; }
        writeCompanionWindow(/*selectMode=*/false);
    });
}

// The window goes into the slot before the slot and mode are selected, so the
// radio never shows what the slot held before.
void IcomCivBackend::writeCompanionWindow(bool selectMode)
{
    ReceiverState& sub = m_receivers[kSub];
    const qint64 now = nowMs();
    const auto address = m_session->civAddress();
    sub.lastWindowWriteMs = now;
    sub.windowHoldUntilMs = now + kEdgeHoldMs;
    sub.blankSweepUntilMs = now + 1000;
    m_companion.windowRetries = selectMode ? m_companion.windowRetries : 0;
    qCInfo(lcIcomPan) << "SUB scope window" << sub.windowTarget->lowerHz << "-"
                      << sub.windowTarget->upperHz << "Hz, mode" << static_cast<int>(sub.scopeMode);
    const ScopeEdgeWindow radio = m_companion.overscan
        ? widenedScopeWindow(sub.windowRange, *sub.windowTarget) : *sub.windowTarget;
    queueWrite(cmdScopeFixedEdge(address, sub.windowRange, kEdgeSlot, radio.lowerHz, radio.upperHz),
               "sub.scope.edgewin", IcomCivScheduler::Priority::Operator);
    if (selectMode) {
        queueWrite(cmdScopeEdgeNumber(address, kEdgeSlot, kSub), "sub.scope.edge",
                   IcomCivScheduler::Priority::Operator);
        queueWrite(cmdScopeMode(address, static_cast<std::uint8_t>(sub.scopeMode), kSub),
                   "sub.scope.mode", IcomCivScheduler::Priority::Operator);
    }
    pumpCiv(now);
}

void IcomCivBackend::followCompanionVfo(std::uint64_t previousHz, bool commanded)
{
    const ReceiverState& sub = m_receivers[kSub];
    if (sub.scopeMode == ScopeMode::Centre) { return; }
    const double width = sub.spanHz > 0 ? sub.spanHz * 2.0 : 500'000.0;
    const double vfo = static_cast<double>(sub.frequencyHz);
    const double low = sub.windowTarget ? static_cast<double>(sub.windowTarget->lowerHz)
                                        : sub.centerHz - width / 2;
    const double high = sub.windowTarget ? static_cast<double>(sub.windowTarget->upperHz)
                                         : sub.centerHz + width / 2;
    if (sub.centerHz == 0 || vfo < low || vfo > high) {
        requestCompanionWindow(vfo, width);
        return;
    }
    if (commanded) { return; }
    if (const auto centre = scopeFollowCentre(low, high, static_cast<double>(previousHz), vfo, 0.10, 0.25)) {
        requestCompanionWindow(*centre, width);
    }
}

void IcomCivBackend::setCompanionScopeMode(int index)
{
    if (!m_companion.open || index < 0 || index > 2) { return; }
    const std::array<ScopeMode, 3> modes{ScopeMode::Centre, ScopeMode::ScrollF, ScopeMode::Fixed};
    ReceiverState& sub = m_receivers[kSub];
    sub.windowTarget.reset();
    queueWrite(cmdScopeMode(m_session->civAddress(), static_cast<std::uint8_t>(modes[index]), kSub),
               "sub.scope.mode", IcomCivScheduler::Priority::Operator);
    pumpCiv(nowMs());
}

void IcomCivBackend::setCompanionPanCenter(double hz, PanCenterIntent intent)
{
    ReceiverState& sub = m_receivers[kSub];
    if (!m_companion.open || !std::isfinite(hz) || sub.spanHz <= 0) { return; }
    if (sub.scopeMode == ScopeMode::Centre) {
        if (intent == PanCenterIntent::Drag) { setCompanionFrequency(hz); }
        return;
    }
    requestCompanionWindow(hz, sub.windowTarget
        ? static_cast<double>(sub.windowTarget->upperHz - sub.windowTarget->lowerHz) : sub.spanHz * 2.0);
}

void IcomCivBackend::setCompanionPanBandwidth(double hz)
{
    ReceiverState& sub = m_receivers[kSub];
    if (!m_companion.open || !std::isfinite(hz) || hz <= 0) { return; }
    if (sub.scopeMode == ScopeMode::Centre) {
        int span = spanForBandwidthHz(static_cast<int>(std::llround(hz)));
        if (span == sub.spanHz && hz != sub.spanHz * 2.0) {
            span = adjacentScopeSpanHz(span, hz < sub.spanHz * 2.0 ? -1 : 1);
        }
        std::vector<std::uint8_t> data{static_cast<std::uint8_t>(kSub)};
        const auto value = encodeFreq(static_cast<std::uint64_t>(span));
        data.insert(data.end(), value.begin(), value.end());
        queueWrite(buildFrameSub(m_session->civAddress(), cmd::kScope, 0x15, data),
                   "sub.scope.span", IcomCivScheduler::Priority::Operator);
        pumpCiv(nowMs());
        return;
    }
    const double centre = sub.windowTarget
        ? (static_cast<double>(sub.windowTarget->lowerHz) + sub.windowTarget->upperHz) / 2.0
        : static_cast<double>(sub.centerHz);
    requestCompanionWindow(centre, hz);
}

// ---------------------------------------------------------------- audio

void IcomCivBackend::onCompanionAudio(const std::vector<float>& interleaved)
{
    if (interleaved.empty() || interleaved.size() % 2 != 0
        || interleaved.size() > static_cast<std::size_t>(PcmFrame::kMaxFrames) * 2
        || !std::ranges::all_of(interleaved, [](float v) { return std::isfinite(v); })) { return; }
    const std::size_t frames = interleaved.size() / 2;
    if (m_companion.open && !m_companionSteady) {
        // The radio silences SUB's channel when its squelch closes.
        bool heard = false;
        for (std::size_t i = 1; i < interleaved.size() && !heard; i += 2) {
            heard = std::abs(interleaved[i]) > 1e-4f;
        }
        if (heard) {
            const qint64 now = nowMs();
            if (now >= m_companion.heardUntilMs) { m_companion.nextPollMs = std::min(m_companion.nextPollMs, now); }
            m_companion.heardUntilMs = now + kHeardHoldMs;
            m_companion.quietShown = false;
        } else if (!m_companion.quietShown && nowMs() >= m_companion.heardUntilMs) {
            m_companion.quietShown = true;
            m_companion.nextPollMs = 0; // one last look, so the S-meter falls back
        }
    }
    const bool open = m_companion.open;
    std::array<QByteArray, 2> streams;
    for (int receiver = 0; receiver < 2; ++receiver) {
        ReceiverState& state = m_receivers[receiver];
        if (!state.audio) {
            state.audio = std::make_unique<Resampler>(m_audioRateHz, kEngineAudioRateHz, 4096);
            m_receivers[1 - receiver].audio =
                std::make_unique<Resampler>(m_audioRateHz, kEngineAudioRateHz, 4096);
        }
    }
    for (int receiver = 0; receiver < 2; ++receiver) {
        std::vector<float> mono(frames);
        for (std::size_t i = 0; i < frames; ++i) { mono[i] = interleaved[i * 2 + receiver]; }
        streams[receiver] = m_receivers[receiver].audio->processMonoToStereo(
            mono.data(), static_cast<int>(frames));
    }
    if (streams[0].isEmpty() || streams[0].size() != streams[1].size()) { return; }

    // With SUB closed here but dual watch on at the radio, both bands were
    // heard before this radio had a second receiver in the app. Keep that.
    const bool mixSub = open || m_companion.watch == true;
    std::array<double, 2> gains{
        m_receivers[0].monitorMute ? 0.0 : 1.0,
        !mixSub ? 0.0 : !open ? (m_receivers[0].monitorMute ? 0.0 : 1.0) : m_receivers[1].monitorMute ? 0.0 : m_companion.gain};
    std::array<std::array<double, 2>, 2> weights{};
    for (int receiver = 0; receiver < 2; ++receiver) {
        const double balance = m_receivers[open ? receiver : 0].monitorPan / 100.0;
        weights[receiver] = {std::min(1.0, 2.0 * (1.0 - balance)), std::min(1.0, 2.0 * balance)};
    }
    QByteArray mixed(streams[0].size(), Qt::Uninitialized);
    const auto* main = reinterpret_cast<const float*>(streams[0].constData());
    const auto* sub = reinterpret_cast<const float*>(streams[1].constData());
    auto* out = reinterpret_cast<float*>(mixed.data());
    for (qsizetype i = 0; i < mixed.size() / static_cast<qsizetype>(sizeof(float)); ++i) {
        const int channel = static_cast<int>(i % 2);
        out[i] = std::clamp(static_cast<float>(main[i] * gains[0] * weights[0][channel]
                                               + sub[i] * gains[1] * weights[1][channel]), -1.0f, 1.0f);
    }
    if (!shouldMuteTxSpeaker(nowMs())) { publishLegacyAudio(mixed); }
    publishLegacySliceAudio(0, streams[0]);
    if (open) { publishLegacySliceAudio(kSub, streams[1]); }
}

}
