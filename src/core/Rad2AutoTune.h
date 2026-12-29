#pragma once

#include <cstdint>
#include <optional>

namespace AetherSDR {

// Puts the dial on a RAD2 station the receiver hears but cannot lock to.
//
// The V2 receiver corrects an offset of up to 31 Hz by itself. From there to
// about 94 Hz it does not lock but reports which way the signal is off
// (rade_mistune()), and that is what this follows. Further off it says nothing,
// or locks to the wrong carrier and plays noise, and nothing is done.
//
// It finds one station and then leaves the dial alone until the operator tunes:
// moving the dial moves transmit too, and following each station of a group in
// turn would drag the whole group along. Holds no radio reference: the caller
// polls it with what the radio and the receiver report, and tunes to what it
// returns.
class Rad2AutoTune {
public:
    // One step brings 31..81 Hz inside the receiver's range, two bring the rest.
    static constexpr double kStepHz = 50.0;
    static constexpr double kMaxFromStartHz = 100.0;
    static constexpr int kSettleMs = 2500;       // a new hint takes about 1.5 s
    static constexpr int kLockMs = 2000;         // sync this long is a station found
    static constexpr int kGiveUpMs = 15000;      // no lock this long after a step
    static constexpr int kSyncLostMs = 600;      // the over has ended, not faded
    static constexpr int kTuneConfirmMs = 2000;  // for the radio to report our step
    static constexpr int kMaxTries = 3;

    struct Input {
        std::int64_t nowMs{0};
        double dialHz{0.0};
        bool synced{false};
        double offsetHz{0.0};  // as received; positive is too high
        int mistune{0};        // +1 the signal is too high, -1 too low, 0 unknown
        bool hold{false};      // transmitting, dial locked, profile loading
    };

    // The frequency to tune to, or nothing. Upper sideband: a signal that is too
    // high needs a higher dial.
    std::optional<double> poll(const Input& in);
    void reset() { *this = Rad2AutoTune{}; }

    bool isDone() const { return m_phase == Phase::Done; }

private:
    enum class Phase { Searching, Locked, Done };

    void start(double dialHz, std::int64_t nowMs);
    std::optional<double> tune(double toHz, std::int64_t nowMs);

    Phase m_phase{Phase::Searching};
    bool m_started{false};
    double m_startHz{0.0};
    double m_dialHz{0.0};      // where the dial should be
    double m_previousHz{0.0};  // still reported until the radio confirms a step
    std::int64_t m_tunedMs{0};
    std::int64_t m_waitUntilMs{0};
    std::int64_t m_syncSinceMs{-1};
    std::int64_t m_syncLostMs{-1};
    double m_offsetHz{0.0};
    bool m_moved{false};
    int m_tries{0};
};

} // namespace AetherSDR
