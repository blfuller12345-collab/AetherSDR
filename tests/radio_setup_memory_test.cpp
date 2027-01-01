// Which workspace and global profile a radio comes back with, and when a radio
// that has not answered is tried again instead of reported as failed.
#include "RadioSetupMemory.h"

#include <cstdio>

using namespace AetherSDR;
using Load = RadioSetupMemory::ProfileLoad;

namespace {
int failures = 0;
void check(bool ok, const char* what)
{
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}
} // namespace

int main()
{
    const QString flex = RadioSetupMemory::keyFor("flex", "1234", "t1");
    const QString icom = RadioSetupMemory::keyFor("icom", "", "t2");
    check(flex != icom && !icom.isEmpty(), "each radio has its own key, with or without a serial");
    check(RadioSetupMemory::keyFor("", "1234", "t1").isEmpty(), "no family, no key");

    RadioSetupMemory memory;
    check(memory.profileLoad(flex, true, true, true) == Load::LastSession,
          "a radio never remembered starts from the last session");
    check(memory.profileLoad(flex, true, true, false) == Load::None,
          "with that turned off nothing is loaded");
    check(memory.setWorkspace(flex, "ssb") && memory.setWorkspace(icom, "fm"), "workspaces are kept");
    check(!memory.setWorkspace(flex, "ssb") && !memory.setWorkspace({}, "x"), "no change, no save");
    check(memory.setProfile(flex, "2M SSB"), "profile is kept");

    // Flex -> 9700 -> Flex in one run.
    memory.setClosedHere(flex, false);
    check(memory.profileLoad(flex, true, false, true) == Load::Named, "switching back loads its profile");
    check(memory.setup(flex).workspace == "ssb" && memory.setup(icom).workspace == "fm",
          "each radio keeps its own workspace");
    check(memory.profileLoad(flex, false, false, true) == Load::None, "a reconnect loads nothing");
    // Closed on the 9700: the Flex's saved session is older than its profile.
    check(memory.profileLoad(flex, true, true, true) == Load::Named,
          "an older last session does not replace the profile");
    memory.setClosedHere(flex, true);
    check(memory.profileLoad(flex, false, true, true) == Load::LastSession,
          "closed on the Flex, the next start restores that session");
    check(memory.profileLoad(flex, true, true, false) == Load::Named,
          "without the last-session option its profile is used");

    check(memory.setBandWorkspace(icom, true, "both") && memory.setBandWorkspace(icom, false, "fm")
              && !memory.setBandWorkspace(icom, true, "both"), "one-band and two-band canvases are kept");
    check(memory.setup(icom).dualWorkspace == "both" && memory.setup(flex).dualWorkspace.isEmpty(),
          "for that radio only");

    {
        RadioSetupMemory named;
        const QList<QPair<QString, QString>> canvases{{"1", "2m SSB Dual"}, {"2", "Icom"}, {"3", "Icom Dual"}, {"4", "Flex"}};
        check(named.adoptBandWorkspaces(icom, canvases), "canvases are picked up by name");
        check(named.setup(icom).dualWorkspace == "3" && named.setup(icom).singleWorkspace == "2", "Icom Dual and Icom");
        check(!named.adoptBandWorkspaces(icom, canvases), "once");
        named.setBandWorkspace(icom, true, {});
        check(!named.adoptBandWorkspaces(icom, canvases) && named.setup(icom).dualWorkspace.isEmpty(),
              "and never over the operator's own choice");
        check(!named.adoptBandWorkspaces(flex, {{"1", "Dual"}, {"2", "Flex"}}), "no pair, no guess");
    }

    check(memory.setWorkspaceHidden(flex, "fm", true) && !memory.setWorkspaceHidden(flex, "fm", true)
              && memory.setup(flex).hiddenWorkspaces == QStringList{"fm"}
              && memory.setup(icom).hiddenWorkspaces.isEmpty(), "a canvas is hidden on one radio only");
    memory.setWorkspaceHidden(flex, "ssb", true);
    check(memory.setWorkspaceHidden(flex, "ssb", false)
              && memory.setup(flex).hiddenWorkspaces == QStringList{"fm"}, "and shown again");

    RadioSetupMemory copy;
    copy.fromJson(memory.toJson());
    check(copy.setup(flex) == memory.setup(flex) && copy.setup(icom) == memory.setup(icom),
          "survives a restart");
    copy.fromJson("not json");
    check(copy.setup(flex) == RadioSetupMemory::Setup{}, "a damaged setting is ignored");

    const auto retry = [](const char* family, const char* kind, qint64 now, const char* reason) {
        return RadioBootWait::shouldRetry(family, kind, 1000, now, reason);
    };
    check(retry("icom", "manual", 1000, "No response from 192.0.2.1"), "a starting Icom is tried again");
    check(retry("icom", "manual", 1000 + RadioBootWait::kWindowMs - 1, "x"), "to the end of the window");
    check(!retry("icom", "manual", 1000 + RadioBootWait::kWindowMs, "x"), "and then it gives up");
    check(!retry("icom", "manual", 2000, "authentication failed — check the user name and password"),
          "a wrong password fails at once");
    check(!retry("flex", "local", 2000, "x") && !retry("icom", "smartlink", 2000, "x"),
          "other radios fail as before");
    check(!RadioBootWait::shouldRetry("icom", "manual", 0, 5, "x"), "no switch, no retry");

    if (!failures) { std::puts("radio_setup_memory_test: ok"); }
    return failures ? 1 : 0;
}
