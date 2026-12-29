// When RAD2 Auto Tune moves the dial, and where to.
#include "core/Rad2AutoTune.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

using namespace AetherSDR;

namespace {
int failures = 0;
void check(bool ok, const char* what)
{
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}

// A receiver as rade_c behaves: it locks within 31 Hz and points the way to 94 Hz.
struct Bench {
    Rad2AutoTune tuner;
    Rad2AutoTune::Input in;
    double stationHz{0.0};
    bool talking{true};
    bool radioFollows{true};
    int moves{0};
    double furthest{0.0};

    Bench(double dial, double station) : stationHz(station) { in.dialHz = dial; }
    void run(int ms)
    {
        for (int t = 0; t < ms; t += 250) {
            in.nowMs += 250;
            const double off = stationHz - in.dialHz;
            in.synced = talking && std::abs(off) <= 31.0;
            in.mistune = talking && !in.synced && std::abs(off) <= 94.0 ? (off > 0 ? 1 : -1) : 0;
            if (in.synced) { in.offsetHz = off; }
            if (const auto to = tuner.poll(in)) {
                ++moves;
                if (radioFollows) { in.dialHz = *to; }
            }
            furthest = std::max(furthest, std::abs(in.dialHz - 1000.0));
        }
    }
};
} // namespace

int main()
{
    for (int off = -94; off <= 94; ++off) {
        Bench b(1000.0, 1000.0 + off);
        b.run(12000);
        check(b.in.synced, "locks to every station within reach");
        const double during = b.in.dialHz;
        b.run(20000);
        check(b.in.dialHz == during, "holds still while the station talks");
        b.talking = false;
        b.run(30000);
        if (std::abs(off) <= 31) { check(b.moves == 0, "no move when it locks by itself"); }
        else { check(std::abs(b.stationHz - b.in.dialHz) <= 5.0, "ends on the station"); }
        check(b.furthest <= Rad2AutoTune::kMaxFromStartHz, "never far from the start");

        const double found = b.in.dialHz;
        b.stationHz = found + 60.0;
        b.talking = true;
        b.run(20000);
        check(b.in.dialHz == found, "does not follow the next station");
        b.in.dialHz = found + 10.0;  // the operator tunes
        b.run(12000);
        check(b.in.synced, "starts again when the operator tunes");
    }
    {
        Bench b(1000.0, 1060.0);
        b.in.hold = true;
        b.run(20000);
        check(b.moves == 0, "nothing while transmitting or locked");
        b.in.hold = false;
        b.run(1000);
        check(b.moves == 0, "nothing on a hint from before the transmission");
        b.run(8000);
        check(b.in.synced, "searches after it");
    }
    {
        Bench b(1000.0, 1060.0);
        b.run(3000);
        check(b.moves == 1, "moved");
        b.talking = false;
        b.stationHz = 5000.0;
        b.run(20000);
        check(b.in.dialHz == 1000.0, "goes back when the station is gone");
    }
    {
        Bench b(1000.0, 1300.0);
        b.in.mistune = 1;
        for (int t = 0; t < 40; ++t) {  // a hint that never ends in a lock
            b.in.nowMs += 1000;
            b.in.mistune = 1;
            if (const auto to = b.tuner.poll(b.in)) {
                b.in.dialHz = *to;
                check(*to <= 1100.0, "stops at the limit");
            }
        }
        check(b.in.dialHz == 1000.0 && b.tuner.isDone(), "goes back and gives up");
    }
    {
        Bench b(1000.0, 1060.0);
        b.radioFollows = false;  // the radio refuses the tune
        b.run(4000);
        check(b.moves == 1, "waits for the radio to report the step");
        b.run(60000);
        check(b.in.dialHz == 1000.0, "leaves a dial that does not move");
    }
    if (failures == 0) { std::puts("rad2_auto_tune_test: ok"); }
    return failures == 0 ? 0 : 1;
}
