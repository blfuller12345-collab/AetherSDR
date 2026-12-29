#include "Rad2AutoTune.h"

#include <cmath>

namespace AetherSDR {

namespace {
bool sameHz(double a, double b) { return std::abs(a - b) < 1.0; }
} // namespace

void Rad2AutoTune::start(double dialHz, std::int64_t nowMs)
{
    reset();
    m_started = true;
    m_startHz = m_dialHz = m_previousHz = dialHz;
    m_waitUntilMs = nowMs + kSettleMs;  // the hint may still be about the last frequency
}

std::optional<double> Rad2AutoTune::tune(double toHz, std::int64_t nowMs)
{
    m_previousHz = m_dialHz;
    m_dialHz = toHz;
    m_tunedMs = nowMs;
    m_waitUntilMs = nowMs + kSettleMs;
    m_syncSinceMs = -1;
    return toHz;
}

std::optional<double> Rad2AutoTune::poll(const Input& in)
{
    const bool confirming = m_started && in.nowMs - m_tunedMs < kTuneConfirmMs
        && !sameHz(m_previousHz, m_dialHz) && sameHz(in.dialHz, m_previousHz);
    if (!m_started || (!sameHz(in.dialHz, m_dialHz) && !confirming)) {
        start(in.dialHz, in.nowMs);  // tuned by the operator, a spot or a program
        return {};
    }
    if (m_phase == Phase::Done) { return {}; }
    if (in.hold || confirming) {
        // The receiver hears nothing of use meanwhile: count from the end of it.
        m_waitUntilMs = in.nowMs + kSettleMs;
        if (in.hold && m_moved) { m_tunedMs = in.nowMs; }
        m_syncSinceMs = m_syncLostMs = -1;
        return {};
    }

    if (in.synced) {
        m_syncLostMs = -1;
        m_offsetHz = in.offsetHz;
        if (m_syncSinceMs < 0) { m_syncSinceMs = in.nowMs; }
        if (in.nowMs - m_syncSinceMs >= kLockMs) {
            m_phase = m_moved ? Phase::Locked : Phase::Done;
        }
        return {};
    }
    m_syncSinceMs = -1;

    if (m_phase == Phase::Locked) {
        // Only locking matters while they talk; a step now would interrupt them.
        // Once they stop, take out the rest, so that they can hear us as well.
        if (m_syncLostMs < 0) { m_syncLostMs = in.nowMs; }
        if (in.nowMs - m_syncLostMs < kSyncLostMs) { return {}; }
        m_phase = Phase::Done;
        const double to = m_dialHz + std::round(m_offsetHz / 10.0) * 10.0;
        if (sameHz(to, m_dialHz) || std::abs(to - m_startHz) > kMaxFromStartHz) { return {}; }
        return tune(to, in.nowMs);
    }

    if (in.nowMs < m_waitUntilMs) { return {}; }
    if (in.mistune != 0) {
        const double to = m_dialHz + (in.mistune > 0 ? kStepHz : -kStepHz);
        if (std::abs(to - m_startHz) <= kMaxFromStartHz) {
            m_moved = true;
            return tune(to, in.nowMs);
        }
        m_phase = Phase::Done;
    } else if (!m_moved || in.nowMs - m_tunedMs < kGiveUpMs) {
        return {};
    } else if (++m_tries >= kMaxTries) {
        m_phase = Phase::Done;
    }
    // Not found: back to where the operator had it.
    m_moved = false;
    if (sameHz(m_dialHz, m_startHz)) { return {}; }
    return tune(m_startHz, in.nowMs);
}

} // namespace AetherSDR
