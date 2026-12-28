#include "core/Rad2ProfileSwitcher.h"

#include <cstdio>

using namespace AetherSDR;
using State = Rad2ProfileSwitcher::State;
using Action = Rad2ProfileSwitcher::Action;

namespace {

int g_failed = 0;

void check(const char* name, bool ok)
{
    std::printf("%s %s\n", ok ? "[ OK ]" : "[FAIL]", name);
    if (!ok) { ++g_failed; }
}

// A radio that does what it is told, polled as MainWindow does.
struct Bench {
    Rad2ProfileSwitcher switcher;
    State radio{false, QStringLiteral("20m"), QStringLiteral("20M"), QStringLiteral("781"),
                {QStringLiteral("20M"), QStringLiteral("40M"), QStringLiteral("2M"),
                 QStringLiteral("RAD2")},
                {QStringLiteral("781"), QStringLiteral("2M 781"), QStringLiteral("RAD2")}};
    bool busy{false};
    int loads{0};
    bool noneRemembered{false};

    void run(int polls = Rad2ProfileSwitcher::kLearnPolls + 2)
    {
        noneRemembered = false;
        while (polls-- > 0) {
            const Action a = switcher.poll(radio, busy);
            if (!a.loadTx.isEmpty()) { radio.tx = a.loadTx; ++loads; }
            if (!a.loadMic.isEmpty()) { radio.mic = a.loadMic; ++loads; }
            noneRemembered = noneRemembered || a.noneRemembered;
        }
    }
    bool on(const char* tx, const char* mic) const
    {
        return radio.tx == QLatin1String(tx) && radio.mic == QLatin1String(mic);
    }
};

void set(State& s, bool rad2, const char* band, const char* tx, const char* mic)
{
    s.rad2 = rad2;
    s.band = QLatin1String(band);
    s.tx = QLatin1String(tx);
    s.mic = QLatin1String(mic);
}

} // namespace

int main()
{
    {
        Bench b;
        b.run();
        check("SSB alone loads nothing", b.loads == 0);
        b.radio.rad2 = true;
        b.run(1);
        check("one report is not enough", b.loads == 0);
        b.run();
        check("RAD2 loads both RAD2 profiles, once", b.on("RAD2", "RAD2") && b.loads == 2);
        b.radio.rad2 = false;
        b.run();
        check("leaving restores both, once", b.on("20M", "781") && b.loads == 4);
    }
    {
        Bench b;
        b.run();
        b.busy = true;
        b.radio.rad2 = true;
        b.run();
        check("nothing loads while transmitting", b.loads == 0);
        b.busy = false;
        b.run(1);
        check("it loads right after", b.on("RAD2", "RAD2"));
        b.busy = true;
        b.radio.rad2 = false;
        b.run();
        check("nothing is restored while transmitting", b.on("RAD2", "RAD2"));
        b.busy = false;
        b.run(1);
        check("it is restored right after", b.on("20M", "781"));
    }
    {
        Bench b;
        set(b.radio, false, "2m", "2M", "2M 781");
        b.run();
        // A global profile brings the band, the mode and the RAD2 profiles.
        set(b.radio, true, "20m", "RAD2", "RAD2");
        b.run();
        b.radio.rad2 = false;
        b.run();
        check("another band's profiles are not restored", b.on("RAD2", "RAD2"));
        check("and the operator is told", b.noneRemembered);
        set(b.radio, false, "20m", "20M", "781");
        b.run();
        b.radio.rad2 = true;
        b.run();
        b.radio.rad2 = false;
        b.run();
        check("picked once, it is remembered", b.on("20M", "781") && !b.noneRemembered);
        b.radio.rad2 = true;
        b.run();
        set(b.radio, false, "2m", "RAD2", "RAD2");
        b.run();
        check("each band gets its own", b.on("2M", "2M 781"));
    }
    {
        Bench b;
        b.run();
        // A global profile's reports arrive one by one: the mode and band first.
        set(b.radio, true, "40m", "20M", "781");
        b.switcher.unsettle();
        b.run(1);
        set(b.radio, true, "40m", "RAD2", "RAD2");
        b.run();
        check("a global RAD2 profile needs no loads", b.loads == 0);
        set(b.radio, false, "2m", "2M", "2M 781");
        b.run();
        check("a global profile that leaves RAD2 keeps its own", b.on("2M", "2M 781") && b.loads == 0);
    }
    {
        Bench b;
        b.run();
        b.radio.rad2 = true;
        b.run();
        b.radio.tx = QStringLiteral("40M");
        b.run();
        check("a profile picked in RAD2 is not fought", b.on("40M", "RAD2"));
        b.radio.rad2 = false;
        b.run();
        check("nor undone on leaving", b.on("40M", "781"));
    }
    {
        Bench b;
        b.run();
        b.radio.rad2 = true;
        b.run();
        // Quit in RAD2; the next launch finds the slice in USB.
        Bench next;
        next.switcher.fromJson(b.switcher.toJson());
        set(next.radio, false, "20m", "RAD2", "RAD2");
        next.run();
        check("a quit in RAD2 is undone at the next launch", next.on("20M", "781"));
    }
    {
        Bench b;
        b.switcher.setTxProfile(QString());
        b.run();
        b.radio.rad2 = true;
        b.run();
        check("Don't Change leaves that one alone", b.on("20M", "RAD2"));
        Rad2ProfileSwitcher copy;
        copy.fromJson(b.switcher.toJson());
        check("and survives a restart", copy.txProfile().isEmpty()
                                            && copy.micProfile() == QLatin1String("RAD2"));
    }
    {
        Bench b;
        b.radio.txProfiles.removeAll(QStringLiteral("RAD2"));
        b.radio.micProfiles.removeAll(QStringLiteral("RAD2"));
        b.run();
        b.radio.rad2 = true;
        b.run();
        b.radio.rad2 = false;
        b.run();
        check("a radio without RAD2 profiles is left alone",
              b.on("20M", "781") && b.loads == 0 && !b.noneRemembered);
    }
    std::printf("%d failed\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
