// What the memory buttons show and which memory each one recalls.
#include "MemoryButtonLayout.h"

#include <cstdio>

using namespace AetherSDR;

namespace {
int failures = 0;
void check(bool ok, const char* what)
{
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}
MemoryEntry entry(int index, double freq, const char* name)
{
    MemoryEntry memory;
    memory.index = index;
    memory.freq = freq;
    memory.name = QString::fromLatin1(name);
    memory.mode = QStringLiteral("FM");
    return memory;
}
} // namespace

int main()
{
    using L = MemoryButtonLayout;
    QMap<int, MemoryEntry> memories;
    for (int i = 0; i < 40; ++i) { memories.insert(i, entry(i, 146.0 + i * 0.02, "")); }
    memories[0].name = "Local ";
    const QString icom = "icom:1";

    L layout;
    check(layout.buttons(icom).isEmpty() && layout.find(icom, memories, 0) < 0,
          "nothing is a button until it is ticked");
    check(layout.setButton(icom, memories, 5, true) && layout.setButton(icom, memories, 0, true),
          "ticking adds a button");
    check(!layout.setButton(icom, memories, 5, true), "ticking twice changes nothing");
    check(layout.find(icom, memories, 5) == 0 && layout.find(icom, memories, 0) == 1,
          "in the order they were ticked");
    check(!layout.setButton(icom, memories, 99, true) && !layout.setButton({}, memories, 1, true)
              && layout.find(icom, memories, -1) < 0, "only real memories on a real radio");
    check(layout.find("flex:2", memories, 5) < 0, "each radio has its own buttons");
    check(layout.setButton(icom, memories, 5, false) && !layout.setButton(icom, memories, 5, false)
              && layout.find(icom, memories, 0) == 0, "unticking closes the gap");

    const L::Button local = layout.buttons(icom)[0];
    check(L::resolve(local, memories) == 0 && L::resolve({}, memories) == -1, "finds its memory");
    QMap<int, MemoryEntry> moved;
    moved.insert(0, entry(0, 144.2, "Other"));
    moved.insert(7, memories[0]);
    check(L::resolve(local, moved) == 7, "follows a renumbered memory");
    moved.remove(7);
    check(L::resolve(local, moved) == -1, "never recalls a stranger in the same slot");
    check(layout.setButton(icom, moved, 0, true) && layout.buttons(icom).size() == 1,
          "a button whose memory is gone gives up its place");
    moved[0] = entry(0, 146.0, "Renamed");
    check(L::resolve(local, moved) == 0, "an edited name is still the same memory");
    moved[0] = entry(0, 147.0, "Local");
    check(L::resolve(local, moved) == 0, "an edited frequency is still the same memory");

    // Two unnamed memories have only their frequency to tell them apart.
    L::Button unnamed{3, 146.06, "", ""};
    QMap<int, MemoryEntry> reused;
    reused.insert(3, entry(3, 147.30, ""));
    check(L::resolve(unnamed, reused) == -1, "an unnamed button ignores another unnamed memory in its slot");
    reused.insert(9, entry(9, 146.06, ""));
    check(L::resolve(unnamed, reused) == 9, "and finds its own frequency elsewhere");

    MemoryEntry repeater = entry(1, 146.88, "A");
    repeater.offsetDir = "down"; repeater.repeaterOffset = 0.6;
    repeater.toneMode = "ctcss_tx"; repeater.toneValue = 167.9;
    L::Tuned on{146.88, "FM", true, "DOWN", 0.6, "CTCSS_TX", 167.9};
    check(L::isTuned(repeater, on), "lit on its own repeater");
    on.toneValue = 103.5;
    check(!L::isTuned(repeater, on), "not on the same frequency with another tone");
    on.toneValue = 167.9; on.offsetDir = "simplex";
    check(!L::isTuned(repeater, on), "nor simplex on its output");
    MemoryEntry simplex = entry(2, 146.52, "Call");
    check(L::isTuned(simplex, {146.52, "FM", true, "simplex", 0.6, "off", 100.0}),
          "simplex without a tone ignores the unused offset and tone");
    MemoryEntry ssb = entry(4, 144.2, "Call"); ssb.mode = "USB"; ssb.toneMode = "ctcss_tx";
    check(L::isTuned(ssb, {144.2, "USB", false, "", 0.0, "off", 0.0}) && !L::isTuned(ssb, {144.2, "CW", false, "", 0.0, "", 0.0}),
          "outside FM only frequency and mode count");

    L full;
    for (int i = 0; i < L::kMaxButtons; ++i) { full.setButton(icom, memories, i, true); }
    check(full.buttons(icom).size() == L::kMaxButtons
              && !full.setButton(icom, memories, L::kMaxButtons, true), "a full bank refuses one more");

    check(L::title(local, memories[0]) == "Local"
              && L::title({5, 146.1, "", ""}, memories[5]) == "M5", "shows the name, or its number");
    check(L::title({0, 146.0, "Local", "HOME"}, memories[0]) == "HOME", "or the operator's own text");
    check(L::frequencyText(146.52) == "146.520" && L::frequencyText(144.2005) == "144.2005"
              && L::frequencyText(50.0) == "50.000", "frequency text");
    check(L::columnsFor(1400, 14) == 14 && L::columnsFor(1400, 3) == 3, "one row when they fit");
    check(L::columnsFor(900, 14) == 7 && L::columnsFor(240, 5) == 3 && L::columnsFor(10, 4) == 1
              && L::columnsFor(500, 0) == 1, "even rows when they do not");

    L copy;
    copy.fromJson(full.toJson());
    check(copy.buttons(icom) == full.buttons(icom), "survives a restart");
    copy.fromJson("{");
    check(copy.buttons(icom).isEmpty(), "a damaged setting is ignored");

    if (!failures) { std::puts("memory_button_layout_test: ok"); }
    return failures ? 1 : 0;
}
