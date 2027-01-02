// IC-9700 second receiver, against a radio that behaves like one on CI-V:
// every command acts on the selected band, and replies come back in order.
// No sockets. The checks that matter most: a MAIN command never executes while
// SUB is selected, and the radio is on MAIN when the key goes down.
#include "core/backends/icom/IcomCivBackend.h"
#include "core/backends/icom/IcomSession.h"
#include "core/backends/icom/IcomStream.h"
#include "core/AppSettings.h"
#include "core/Resampler.h"
#include "models/PanadapterModel.h"
#include "models/RadioModel.h"
#include "models/SliceModel.h"
#include "TestSettingsProfile.h"
#include "TxTestAuthority.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QPointer>
#include <QThread>
#include <QTimer>
#include <array>
#include <cmath>
#include <cstdio>
#include <deque>
#include <map>
#include <random>
#include <vector>

using namespace AetherSDR;
using namespace AetherSDR::icom;
using Bytes = std::vector<std::uint8_t>;

namespace AetherSDR::icom {
struct IcomStreamTestAccess {
    static void capture(IcomStream& stream, std::function<void(std::span<const std::uint8_t>)> sink)
    {
        stream.m_testWriter = std::move(sink);
        stream.m_ready = true;
    }
};
struct IcomCivBackendTestAccess {
    static void modInputs(IcomCivBackend& b, int voice, int data, bool dataMode, std::optional<bool> pcAudio)
    {
        b.m_dataOffModInput = voice;
        b.m_dataModInput = data;
        b.m_dataMode = dataMode;
        b.m_pcAudioEnabled = pcAudio;
        b.checkModInput();
    }
    static void prepare(IcomCivBackend& b, std::function<void(std::span<const std::uint8_t>)> sink)
    {
        b.m_session = std::make_unique<IcomSession>();
        b.m_session->setCivAddress(0xa2);
        b.m_session->m_serial = new IcomStream(b.m_session.get());
        IcomStreamTestAccess::capture(*b.m_session->m_serial, std::move(sink));
        b.m_session->m_rxCodec.store(AudioCodec::Lpcm2ch16);
        b.m_model = &unknownModel();
        b.m_connected = true;
        b.m_sessionGeneration = 7;
        emit b.connected();
        CivFrame id;
        id.from = 0xa2; id.to = kControllerAddress; id.cmd = cmd::kReadId;
        id.hasSub = true; id.sub = 0; id.data = {0xa2};
        b.onCivFrame(id, 7);
    }
    static void frame(IcomCivBackend& b, const CivFrame& f) { b.onCivFrame(f, 7); }
    static void tick(IcomCivBackend& b) { b.onMeterTick(); }
    static void link(IcomCivBackend& b) { b.onLinkTick(); }
    static void audio(IcomCivBackend& b, const std::vector<float>& pcm) { b.onAudio(pcm); }
    static bool open(const IcomCivBackend& b) { return b.m_companion.open; }
    static bool opening(const IcomCivBackend& b) { return b.m_companion.opening; }
    static bool visiting(const IcomCivBackend& b)
    { return b.m_companion.phase != IcomCivBackend::CompanionPhase::Idle; }
    static std::uint64_t main(const IcomCivBackend& b) { return b.m_frequencyHz; }
    static std::uint64_t sub(const IcomCivBackend& b) { return b.m_receivers[1].frequencyHz; }
    static CivMode subMode(const IcomCivBackend& b) { return b.m_receivers[1].mode; }
    static bool keyed(const IcomCivBackend& b) { return b.m_keyed; }
    static int faults(const IcomCivBackend& b) { return b.m_companion.faults; }
    static QString state(const IcomCivBackend& b)
    {
        const auto& c = b.m_companion;
        return QStringLiteral("phase %1 acks %2 jobs %3 depth %4 inflight %5 watch %6").arg(int(c.phase)).arg(c.acksOwed)
            .arg(c.jobs.size()).arg(b.m_civScheduler.stats().queueDepth).arg(b.m_civScheduler.stats().inFlightCount)
            .arg(c.watch.value_or(false));
    }
    static void disconnectWrites(IcomCivBackend& b) { b.sendDisconnectSafetyWrites(true); }
};
}
using Access = IcomCivBackendTestAccess;

int failures = 0;
void check(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    failures += !ok;
}

// ---- the radio
struct FakeRadio : QObject {
    struct Band { std::uint64_t hz; std::uint8_t mode = 5; std::uint8_t filter = 1; std::uint8_t data = 0;
                  std::map<int, int> level; std::map<int, int> function; };
    std::array<Band, 2> band{{{146'520'000}, {446'000'000}}};
    int selected = 0;
    bool watch = true;
    bool satellite = false;
    bool keyed = false;
    int keyedOnSub = 0;
    int selects = 0;
    int swaps = 0;
    int swappedWhileKeyed = 0;
    bool refuseSwap = false;
    int scopeBand = 0;
    int scopeTurns = 0;
    int screen = 0;
    // SUB's scope window. A radio that takes an edge write only for the band on
    // screen keeps showing the old one until asked while SUB is up.
    std::uint64_t subLow = 446'002'000, subHigh = 446'999'000;
    bool edgesNeedScreen = false;
    bool mainEdges = false;         // MAIN's sweeps obey its edge writes too
    std::uint64_t mainLow = 0, mainHigh = 0;
    int subMode = 3;
    int delayMs = 2;
    double loss = 0.0;
    bool mute = false;              // answers nothing
    std::vector<Bytes> log;
    std::vector<std::pair<int, std::uint64_t>> tunes;
    std::mt19937 rng{9700};
    IcomCivBackend* backend = nullptr;
    std::deque<std::pair<qint64, Bytes>> replies;
    QElapsedTimer clock;

    FakeRadio() { clock.start(); }
    static int bandOf(std::uint64_t hz) { return hz < 200'000'000 ? 0 : hz < 1'000'000'000 ? 1 : 2; }
    void receive(std::span<const std::uint8_t> packet)
    {
        for (std::size_t i = 0; i + 5 < packet.size(); ++i) {
            if (packet[i] == 0xfe && packet[i + 1] == 0xfe && packet[i + 2] == 0xa2) {
                std::size_t end = i;
                while (end < packet.size() && packet[end] != 0xfd) { ++end; }
                execute(Bytes(packet.begin() + i + 4, packet.begin() + end));
                i = end;
            }
        }
    }
    bool dropped() { return loss > 0 && std::uniform_real_distribution<>(0, 1)(rng) < loss; }
    void reply(Bytes body)
    {
        if (mute || dropped()) { return; }
        replies.emplace_back(clock.elapsed() + delayMs, std::move(body));
    }
    void ok() { reply({0xfb}); }
    void ng() { reply({0xfa}); }
    void execute(const Bytes& b)
    {
        if (dropped()) { return; }
        log.push_back(b);
        Band& s = band[selected];
        const auto bcd = [](int v) { return Bytes{static_cast<std::uint8_t>(v / 100),
            static_cast<std::uint8_t>((v / 10 % 10) << 4 | v % 10)}; };
        switch (b[0]) {
        case 0x03: { Bytes r{0x03}; for (auto v : encodeFreq(s.hz)) r.push_back(v); reply(r); return; }
        case 0x04: reply({0x04, s.mode, s.filter}); return;
        case 0x05: {
            const auto hz = decodeFreq(std::span(b).subspan(1));
            if (!hz || bandOf(*hz) == bandOf(band[1 - selected].hz)) { ng(); return; }
            s.hz = *hz; tunes.emplace_back(selected, *hz); ok(); return; }
        case 0x06: s.mode = b[1]; if (b.size() > 2) s.filter = b[2]; ok(); return;
        case 0x07:
            if (b.size() == 2 && (b[1] == 0xd0 || b[1] == 0xd1)) {
                if (b[1] == 0xd1 && !watch) { ng(); return; }
                selected = b[1] & 1; selects += selected; ok(); return; }
            if (b.size() == 2 && b[1] == 0xb0) {
                ++swaps; swappedWhileKeyed += keyed;
                if (refuseSwap) { ng(); return; }
                std::swap(band[0], band[1]); ok(); return; }
            ng(); return;
        case 0x14: case 0x15: {
            if (b[0] == 0x14 && b[1] == 0x19) {
                if (b.size() == 2) { auto v = bcd(screen); reply({0x14, 0x19, v[0], v[1]}); return; }
                screen = b[2] * 100 + (b[3] >> 4) * 10 + (b[3] & 15); ok(); return;
            }
            if (b.size() == 2) { auto v = bcd(b[0] == 0x15 ? 120 : s.level[b[1]]);
                reply({b[0], b[1], v[0], v[1]}); return; }
            s.level[b[1]] = b[2] * 100 + (b[3] >> 4) * 10 + (b[3] & 15); ok(); return; }
        case 0x16:
            if (b.size() == 2) { int v = b[1] == 0x59 ? watch : b[1] == 0x5a ? satellite : s.function[b[1]];
                reply({0x16, b[1], static_cast<std::uint8_t>(v)}); return; }
            if (b[1] == 0x59) watch = b[2]; else s.function[b[1]] = b[2];
            ok(); return;
        case 0x1a:
            if (b.size() == 2 && b[1] == 6) { reply({0x1a, 6, s.data, s.data ? s.filter : std::uint8_t(0)}); return; }
            if (b.size() == 4 && b[1] == 6) { s.data = b[2]; ok(); return; }
            ng(); return;
        case 0x19: reply({0x19, 0, 0xa2}); return;
        case 0x1c:
            if (b.size() == 2) { reply({0x1c, b[1], static_cast<std::uint8_t>(b[1] == 0 && keyed)}); return; }
            if (b[1] == 0) { keyed = b[2]; if (keyed && selected) ++keyedOnSub; }
            ok(); return;
        case 0x26:
            if (b.size() == 2) { reply({0x26, b[1], s.mode, s.data, s.filter}); return; }
            s.mode = b[2]; s.data = b[3]; s.filter = b[4]; ok(); return;
        case 0x27:
            if (b.size() == 3 && b[1] == 0x12) { scopeBand = b[2]; ++scopeTurns; }
            if (b.size() == 3 && (b[1] == 0x14 || b[1] == 0x16)) { reply({0x27, b[1], b[2], 3}); return; }
            if (b.size() == 14 && b[1] == 0x1e && b[2] == 2 && (!edgesNeedScreen || scopeBand == 1)) {
                subLow = *decodeFreq(std::span(b).subspan(4, 5));
                subHigh = *decodeFreq(std::span(b).subspan(9, 5));
            }
            if (mainEdges && b.size() == 14 && b[1] == 0x1e && b[2] == 1) {
                mainLow = *decodeFreq(std::span(b).subspan(4, 5));
                mainHigh = *decodeFreq(std::span(b).subspan(9, 5));
            }
            if (b.size() == 4 && b[1] == 0x14 && b[2] == 1) { subMode = b[3]; }
            ok(); return;
        default: if (b.size() <= 2) { ng(); } else { ok(); } return;
        }
    }
    void broadcast(const Bytes& body) { deliver(body, kBroadcastAddress); }
    void deliver(const Bytes& body, std::uint8_t to = kControllerAddress)
    {
        Bytes wire{0xfe, 0xfe, to, 0xa2};
        wire.insert(wire.end(), body.begin(), body.end());
        wire.push_back(0xfd);
        if (const auto f = parseFrame(wire)) { Access::frame(*backend, *f); }
    }
    void run(int ms)
    {
        QElapsedTimer t; t.start();
        qint64 lastTick = -100;
        while (t.elapsed() < ms) {
            while (!replies.empty() && replies.front().first <= clock.elapsed()) {
                const Bytes body = replies.front().second;
                replies.pop_front();
                deliver(body);
            }
            if (t.elapsed() - lastTick >= 10) { lastTick = t.elapsed(); Access::tick(*backend); }
            QCoreApplication::processEvents();
            QThread::usleep(300);
        }
    }
    void sweep(int receiver)
    {
        const std::uint64_t c = band[receiver].hz;
        Bytes b{0x27, 0, static_cast<std::uint8_t>(receiver), 1, 1, static_cast<std::uint8_t>(receiver ? subMode : 3)};
        for (auto hz : {receiver ? subLow : mainLow ? mainLow : c - 250'000,
                        receiver ? subHigh : mainHigh ? mainHigh : c + 250'000}) { for (auto v : encodeFreq(hz)) b.push_back(v); }
        b.push_back(0);
        for (int i = 0; i < 475; ++i) { b.push_back(static_cast<std::uint8_t>(20 + receiver)); }
        deliver(b);
    }
};

struct Rig {
    IcomCivBackend backend;
    FakeRadio radio;
    std::map<int, SliceDelta> slice;
    std::vector<QString> order;
    std::map<int, int> sweeps;
    std::map<QString, double> centre;
    std::vector<QString> warnings;
    std::vector<PcmFrame> speaker;
    int subMeter = 0;
    Rig()
    {
        radio.backend = &backend;
        QObject::connect(&backend, &IRadioBackend::sliceChanged, [this](int id, const SliceDelta& d) {
            order.push_back(QStringLiteral("slice%1").arg(id));
            auto& s = slice[id];
            if (d.frequency) s.frequency = d.frequency;
            if (d.mode) s.mode = d.mode;
            if (d.txSlice) s.txSlice = d.txSlice;
            if (d.active) s.active = d.active;
            if (d.audioPan) s.audioPan = d.audioPan;
            if (d.audioMute) s.audioMute = d.audioMute;
            if (d.squelchLevel) s.squelchLevel = d.squelchLevel;
        });
        QObject::connect(&backend, &IRadioBackend::panCenterBandwidthChanged,
            [this](const QString& id, double mhz, double) { order.push_back(QStringLiteral("pan") + id); centre[id] = mhz; });
        QObject::connect(&backend, &IRadioBackend::spectrumFrameReady,
            [this](int id, const QByteArray&) { ++sweeps[id]; });
        QObject::connect(&backend, &IRadioBackend::configurationWarning,
            [this](const QString& w) { warnings.push_back(w); });
        QObject::connect(&backend, &IRadioBackend::meterUpdate, [this](const QString& id, double) {
            subMeter += id == QLatin1String("SLC1:LEVEL"); });
        Access::prepare(backend, [this](std::span<const std::uint8_t> p) { radio.receive(p); });
        radio.run(1500);
        warnings.clear();
    }
    bool open()
    {
        order.clear();
        const bool asked = backend.createPanadapter();
        radio.run(700);
        return asked && Access::open(backend);
    }
    bool settledOnMain()
    {
        for (int i = 0; i < 60 && (Access::visiting(backend) || radio.selected); ++i) { radio.run(10); }
        return radio.selected == 0;
    }
};

void testOpenTuneClose()
{
    Rig r;
    check(Access::main(r.backend) == 146'520'000, "MAIN read at connect");
    check(r.backend.capabilities().maxPanadapters == 2, "two panadapters offered");
    check(r.open(), "second panadapter opens");
    const auto pan = std::find(r.order.begin(), r.order.end(), QStringLiteral("pan1"));
    const auto slice = std::find(r.order.begin(), r.order.end(), QStringLiteral("slice1"));
    check(pan != r.order.end() && slice != r.order.end() && pan < slice, "the pan comes before its slice");
    check(std::abs(*r.slice[1].frequency - 446.0) < 1e-6 && *r.slice[1].mode == QLatin1String("FM"),
          "SUB shows its own frequency and mode");
    check(*r.slice[0].txSlice && !*r.slice[1].txSlice, "MAIN carries the transmit mark");
    check(r.backend.receiversHoldSeparateBands(), "bands are declared separate while open");

    r.backend.setSliceFrequency(1, 446'100'000);
    r.backend.setSliceFrequency(0, 146'550'000);
    r.radio.run(300);
    check(r.radio.band[1].hz == 446'100'000 && r.radio.band[0].hz == 146'550'000, "each tune lands on its own band");
    check(Access::sub(r.backend) == 446'100'000 && Access::main(r.backend) == 146'550'000, "and reads back there");

    r.backend.setSliceMode(1, QStringLiteral("USB"));
    r.backend.setSliceSquelch(1, true, 50);
    r.radio.run(400);
    check(r.radio.band[1].mode == 1 && r.radio.band[0].mode == 5, "mode changes SUB only");
    check(r.radio.band[1].level[3] > 100 && r.radio.band[0].level[3] == 0, "squelch changes SUB only");

    r.radio.band[1].hz = 446'225'000; // the radio's own dial
    r.radio.run(900);
    check(std::abs(*r.slice[1].frequency - 446.225) < 1e-6, "SUB follows the radio's dial");
    check(r.subMeter > 0, "SUB S-meter updates");

    r.warnings.clear();
    r.backend.setSliceFrequency(1, 146'000'000);
    r.radio.run(200);
    check(!r.warnings.empty() && r.radio.band[1].hz == 446'225'000, "SUB refuses MAIN's band with a reason");

    check(r.backend.removePanadapter(QStringLiteral("1")), "second panadapter closes");
    r.radio.run(300);
    check(r.settledOnMain() && !r.radio.watch && r.radio.scopeBand == 0,
          "closing leaves MAIN selected, MAIN scope and one band");
    const auto tunes = r.radio.tunes.size();
    r.backend.setSliceFrequency(1, 440'000'000);
    r.radio.run(100);
    check(r.radio.tunes.size() == tunes, "a late SUB tune does not reach MAIN");
    check(r.open(), "it opens again");
}

void testDualWatchAndSatellite()
{
    {
        Rig r;
        r.radio.watch = false;
        check(r.open() && r.radio.watch, "dual watch is turned on when needed");
        r.backend.removePanadapter(QStringLiteral("1"));
        r.radio.run(300);
        check(!r.radio.watch, "and off again on close");
    }
    {
        Rig r;
        r.radio.satellite = true;
        check(!r.open() && !r.warnings.empty(), "Satellite mode refuses with a reason");
    }
    {
        Rig r;
        r.open();
        r.radio.watch = false;
        r.radio.run(2600);
        check(!Access::open(r.backend) && !r.warnings.empty(), "dual watch off at the radio closes SUB");
        check(r.radio.selected == 0, "on MAIN");
    }
}

void testScopeTurns()
{
    Rig r;
    r.open();
    r.sweeps.clear();
    const int turns = r.radio.scopeTurns;
    for (int i = 0; i < 60; ++i) { r.radio.run(33); r.radio.sweep(r.radio.scopeBand); }
    std::printf("     turns %d, MAIN sweeps %d, SUB sweeps %d\n", r.radio.scopeTurns - turns, r.sweeps[0], r.sweeps[1]);
    check(r.radio.scopeTurns - turns >= 6, "the scope takes turns");
    check(r.sweeps[0] > 15 && r.sweeps[1] > 15, "both panadapters get pictures");
    check(std::none_of(r.warnings.begin(), r.warnings.end(),
        [](const QString& w) { return w.contains(QLatin1String("SUB scope")); }), "no SUB-scope warning");
    // A sweep is filed by its frequencies, whatever its selector byte says.
    r.radio.run(900);
    const int main = r.sweeps[0], sub = r.sweeps[1];
    r.radio.band[1].hz = 446'000'000;
    r.radio.sweep(1);
    r.radio.run(700);
    check(r.sweeps[1] == sub + 1 && r.sweeps[0] == main, "a 70 cm sweep never paints the 2 m panadapter");
}

void testCentering(bool edgesNeedScreen)
{
    Rig r;
    r.radio.edgesNeedScreen = edgesNeedScreen;
    r.open();
    for (int i = 0; i < 150; ++i) { r.radio.run(33); r.radio.sweep(r.radio.scopeBand); }
    std::printf("     SUB window %llu-%llu, shown centre %.4f\n", (unsigned long long)r.radio.subLow,
                (unsigned long long)r.radio.subHigh, r.centre[QStringLiteral("1")]);
    check(std::abs(r.centre[QStringLiteral("1")] - 446.0) < 0.002
          && std::llabs((long long)(r.radio.subLow + r.radio.subHigh) / 2 - 446'000'000) < 2000,
          edgesNeedScreen ? "446.000 is centered when edges need the screen" : "446.000 is centered");
}

void testSmoothAndSteady()
{
    Rig r;
    r.open();
    std::map<int, std::vector<qint64>> at;
    QElapsedTimer t; t.start();
    QObject::connect(&r.backend, &IRadioBackend::spectrumFrameReady,
                     [&](int id, const QByteArray&) { at[id].push_back(t.elapsed()); });
    const auto gap = [&](int id, std::size_t skip) {
        qint64 worst = 0;
        for (std::size_t i = skip + 1; i < at[id].size(); ++i) { worst = std::max(worst, at[id][i] - at[id][i - 1]); }
        return worst;
    };
    for (int i = 0; i < 240; ++i) { r.radio.run(33); r.radio.sweep(r.radio.scopeBand); }
    std::printf("     pictures: MAIN %zu, worst gap %lld ms; SUB %zu, worst gap %lld ms\n", at[0].size(),
                (long long)gap(0, 40), at[1].size(), (long long)gap(1, 40));
    check(at[0].size() > 80 && at[1].size() > 80 && gap(0, 40) <= 160 && gap(1, 40) <= 160,
          "pictures come evenly instead of in bursts");

    r.backend.setSteadyRadioDisplay(true);
    r.radio.run(700);
    for (int band : {1, 0}) {
        SliceControlRequest pick;
        pick.field = SliceControlRequest::Field::ActiveSlice;
        pick.value = true;
        r.backend.requestSliceControl(band, pick);
        r.radio.run(700);
        const int turns = r.radio.scopeTurns;
        r.radio.run(3000);
        check(r.radio.scopeBand == band && r.radio.scopeTurns == turns,
              band ? "steady: the scope stays on 70 cm when it is clicked" : "steady: and on 2 m");
    }
    const int selects = r.radio.selects;
    r.radio.run(6000);
    std::printf("     steady on 2 m: SUB selected %d times in 6 s\n", r.radio.selects - selects);
    check(r.radio.selects - selects <= 2, "steady: the top/bottom highlight is left alone");
    r.backend.setSliceFrequency(1, 446'075'000);
    r.radio.run(300);
    check(r.radio.band[1].hz == 446'075'000, "steady: SUB still tunes at once");
}

// The 3D corners: each band's window on the radio is 1/0.60 of its view, and the
// pictures must come as evenly as without it.
void testOverscan()
{
    Rig r;
    r.radio.mainEdges = true;
    r.open();
    const auto play = [&](int sweeps) {
        for (int i = 0; i < sweeps; ++i) { r.radio.run(33); r.radio.sweep(r.radio.scopeBand); }
    };
    play(60);
    std::map<QString, double> width;
    std::map<int, SpectrumCoverage> coverage;
    std::map<int, std::vector<qint64>> at;
    QElapsedTimer t; t.start();
    QObject::connect(&r.backend, &IRadioBackend::panCenterBandwidthChanged,
                     [&](const QString& id, double, double w) { width[id] = w; });
    QObject::connect(&r.backend, &IRadioBackend::spectrumFrameReady,
                     [&](int id, const QByteArray&, const SpectrumCoverage& c) {
                         coverage[id] = c;
                         at[id].push_back(t.elapsed());
                     });
    for (const auto& id : {QStringLiteral("0"), QStringLiteral("1")}) {
        r.backend.setPanOverscan(id, true);
        r.backend.setPanBandwidth(id, 300'000.0);
    }
    play(120);
    at.clear();
    play(160);
    for (int id : {0, 1}) {
        const QString pan = QString::number(id);
        qint64 worst = 0;
        for (std::size_t i = 1; i < at[id].size(); ++i) { worst = std::max(worst, at[id][i] - at[id][i - 1]); }
        const SpectrumCoverage& c = coverage[id];
        std::printf("     band %d: view %.3f MHz, radio %.3f-%.3f, worst gap %lld ms\n", id,
                    width[pan], c.lowMhz, c.highMhz, (long long)worst);
        check(std::abs(width[pan] - 0.3) < 0.0011, "the view is the one asked for");
        check(c.valid() && c.unsmoothed && std::abs(c.highMhz - c.lowMhz - 0.5) < 0.0021,
              "and the radio's wider sweep comes with it");
        check(at[id].size() > 40 && worst <= 160, "pictures with the wider sweep still come evenly");
    }
    check(std::abs(r.centre[QStringLiteral("1")] - 446.0) < 0.002, "SUB stays centered");

    r.backend.setPanOverscan(QStringLiteral("1"), false);
    play(120);
    check(std::abs(width[QStringLiteral("1")] - 0.3) < 0.0011 && coverage[1].empty()
              && r.radio.subHigh - r.radio.subLow <= 301'000, "turned off, the radio's window is the view again");
}

void testScreen()
{
    const auto kept = [] { return AppSettings::instance().value("Ic9700ScreenRestore", "").toString(); };
    {
        Rig r;
        r.radio.screen = 180;
        r.backend.setDimRadioScreen(true);
        r.radio.run(100);
        check(r.radio.screen == 180, "one band: the radio's screen is left alone");
        r.open();
        check(r.radio.screen == 0 && kept() == QLatin1String("180"), "both bands: the radio's screen is dimmed");
        r.backend.removePanadapter(QStringLiteral("1"));
        r.radio.run(300);
        check(r.radio.screen == 180 && kept().isEmpty(), "back to one: its brightness returns");
        r.open();
        r.backend.setDimRadioScreen(false);
        r.radio.run(100);
        check(r.radio.screen == 180, "turning the choice off brings it back");
        r.backend.setDimRadioScreen(true);
        r.radio.run(200);
        check(r.radio.screen == 0, "and on dims it again");
        Access::disconnectWrites(r.backend);
        check(r.radio.screen == 180, "disconnecting brings it back");
    }
    AppSettings::instance().setValue("Ic9700ScreenRestore", "150");
    Rig r;
    check(r.radio.screen == 150 && kept().isEmpty(), "a screen left dim by a crash is put back at connect");
}

void testCalm()
{
    Rig r;
    r.open();
    r.radio.run(1500);
    const auto hear = [&r](float sub, int ms) {
        const int before = r.radio.selects;
        QElapsedTimer t; t.start();
        while (t.elapsed() < ms) {
            std::vector<float> pcm(960 * 2);
            for (int i = 0; i < 960; ++i) { pcm[i * 2 + 1] = i % 2 ? sub : -sub; }
            Access::audio(r.backend, pcm);
            r.radio.run(20);
        }
        return r.radio.selects - before;
    };
    const int quiet = hear(0.0f, 4000), heard = hear(0.2f, 4000);
    std::printf("     SUB selected %d times in 4 s quiet, %d heard\n", quiet, heard);
    check(quiet <= 4 && heard >= 10, "the radio's display is left alone while SUB is squelched");
}

void testTransmit()
{
    Rig r;
    r.open();
    TxTestAuthority authority;
    int late = 0, overs = 0;
    std::mt19937 rng{1};
    for (int i = 0; i < 40; ++i) {
        r.backend.setSliceFrequency(1, 446'000'000 + 12'500 * (i % 20));
        r.radio.run(static_cast<int>(rng() % 30));
        QElapsedTimer t; t.start();
        r.backend.setKeying(true, authority.operation);
        while (!r.radio.keyed && t.elapsed() < 500) { r.radio.run(1); }
        late = std::max<int>(late, t.elapsed());
        overs += r.radio.keyed;
        const int selects = r.radio.selects;
        r.radio.run(120);
        if (r.radio.selects != selects) { ++failures; std::printf("FAIL SUB visited while keyed\n"); }
        t.restart();
        r.backend.setKeying(false, authority.operation);
        while (r.radio.keyed && t.elapsed() < 500) { r.radio.run(1); }
        late = std::max<int>(late, t.elapsed());
        r.radio.run(60);
    }
    std::printf("     slowest key or unkey %d ms over %d overs\n", late, overs);
    check(overs == 40 && r.radio.keyedOnSub == 0, "the radio is on MAIN every time the key goes down");
    check(late <= 60, "keying is not held up by SUB");
    r.radio.run(400);
    check(Access::sub(r.backend) == r.radio.band[1].hz, "the last SUB tune still lands after the over");
}

void testStress(double loss)
{
    Rig r;
    r.open();
    r.radio.loss = loss;
    r.radio.tunes.clear();
    std::mt19937 rng{42};
    for (int i = 0; i < 250; ++i) {
        switch (rng() % 5) {
        case 0: r.backend.setSliceFrequency(0, 144'000'000 + 5000 * (rng() % 800)); break;
        case 1: r.backend.setSliceFrequency(1, 440'000'000 + 5000 * (rng() % 1900)); break;
        case 2: r.backend.setSliceMode(0, rng() % 2 ? QStringLiteral("FM") : QStringLiteral("USB")); break;
        case 3: r.backend.setSliceSquelch(1, true, rng() % 100); break;
        case 4: r.backend.setPanCenter(QStringLiteral("1"), 446'000'000.0 + (rng() % 200) * 1000.0,
                                       IRadioBackend::PanCenterIntent::Drag); break;
        }
        r.radio.run(static_cast<int>(rng() % 25));
    }
    r.radio.loss = 0;
    r.backend.setSliceMode(0, QStringLiteral("FM"));
    r.backend.setSliceMode(1, QStringLiteral("USB"));
    r.backend.setSliceFrequency(0, 145'000'000);
    r.backend.setSliceFrequency(1, 445'000'000);
    r.radio.run(3500);
    const bool clean = std::all_of(r.radio.tunes.begin(), r.radio.tunes.end(),
        [](const auto& t) { return FakeRadio::bandOf(t.second) == t.first; });
    std::printf("     loss %.0f%%: %zu tunes, %d visit faults, %d SUB selects\n", loss * 100,
                r.radio.tunes.size(), Access::faults(r.backend), r.radio.selects);
    std::printf("     radio MAIN %llu SUB %llu, app MAIN %llu SUB %llu, open %d, %s\n", (unsigned long long)r.radio.band[0].hz,
                (unsigned long long)r.radio.band[1].hz, (unsigned long long)Access::main(r.backend),
                (unsigned long long)Access::sub(r.backend), Access::open(r.backend), qPrintable(Access::state(r.backend)));
    for (const auto& w : r.warnings) { std::printf("     warned: %s\n", qPrintable(w)); }
    check(clean, "no tune ever executed on the other band");
    check(r.radio.band[0].hz == 145'000'000 && r.radio.band[1].hz == 445'000'000, "both bands end where asked");
    check(r.radio.band[0].mode == 5 && r.radio.band[1].mode == 1, "with their own modes");
    check(Access::main(r.backend) == 145'000'000 && Access::sub(r.backend) == 445'000'000, "and the app agrees");
    check(r.settledOnMain(), "the radio is left on MAIN");
}

void testSwapOnRadio()
{
    Rig r;
    r.open();
    std::swap(r.radio.band[0], r.radio.band[1]);
    r.radio.run(4500);
    check(Access::main(r.backend) == 446'000'000 && Access::sub(r.backend) == 146'520'000,
          "a band swap on the radio is followed");
}

// TX on the other band: the radio swaps MAIN and SUB, once, and never keyed.
void testTransmitBand()
{
    Rig r;
    r.open();
    TxTestAuthority authority;
    SliceControlRequest tx;
    tx.field = SliceControlRequest::Field::TxSlice;
    tx.value = true;

    r.radio.band[1].mode = 1; // USB, so that the mode is seen to follow
    r.radio.run(900);
    r.warnings.clear();
    check(r.backend.requestSliceControl(1, tx) == ReceiveDispatch::Dispatched, "TX can be put on 440");
    check(r.backend.requestSliceControl(1, tx) != ReceiveDispatch::Dispatched, "a second click is not a second swap");
    r.backend.setKeying(true, authority.operation);
    r.radio.run(20);
    check(!r.radio.keyed, "no PTT before the radio has confirmed the swap");
    r.radio.run(900);
    std::printf("     swaps %d, MAIN %llu, SUB %llu\n", r.radio.swaps,
                (unsigned long long)Access::main(r.backend), (unsigned long long)Access::sub(r.backend));
    check(r.radio.swaps == 1 && r.radio.band[0].hz == 446'000'000 && Access::main(r.backend) == 446'000'000
              && Access::sub(r.backend) == 146'520'000, "440 is MAIN and 2 m is SUB");
    check(std::abs(*r.slice[0].frequency - 446.0) < 1e-6 && *r.slice[0].txSlice && !*r.slice[1].txSlice,
          "the TX mark is on 440");
    check(*r.slice[0].mode == QLatin1String("USB"), "with 440's own mode");
    r.backend.setKeying(true, authority.operation);
    r.radio.run(60);
    check(r.radio.keyed && r.radio.keyedOnSub == 0 && r.radio.band[0].hz == 446'000'000, "and PTT transmits there");

    r.warnings.clear();
    check(r.backend.requestSliceControl(1, tx) == ReceiveDispatch::Unsupported && !r.warnings.empty(),
          "no swap while transmitting");
    r.backend.setKeying(false, authority.operation);
    r.radio.run(300);
    check(r.radio.swaps == 1 && r.radio.swappedWhileKeyed == 0, "none was sent either");

    check(r.backend.requestSliceControl(1, tx) == ReceiveDispatch::Dispatched, "and back to 2 m");
    r.radio.run(1200);
    check(r.radio.swaps == 2 && Access::main(r.backend) == 146'520'000, "2 m is MAIN again");

    r.radio.refuseSwap = true;
    r.warnings.clear();
    (void)r.backend.requestSliceControl(1, tx);
    r.radio.run(2500);
    check(Access::main(r.backend) == 146'520'000 && *r.slice[0].txSlice && !r.warnings.empty(),
          "a refused swap leaves TX on 2 m and says so");
    r.backend.setKeying(true, authority.operation);
    r.radio.run(60);
    check(r.radio.keyed, "and PTT works again");
    r.backend.setKeying(false, authority.operation);
    r.radio.run(100);
}

void testSilence()
{
    Rig r;
    r.open();
    r.backend.setSliceFrequency(1, 446'500'000);
    r.radio.mute = true;
    r.radio.run(4000);
    r.radio.mute = false;
    r.radio.run(2500);
    check(r.settledOnMain() && Access::sub(r.backend) == r.radio.band[1].hz, "it recovers after the radio goes quiet");
    // Disconnect during a visit.
    for (int i = 0; i < 200 && !r.radio.selected; ++i) {
        r.backend.setSliceFrequency(1, 446'000'000 + i * 1000);
        r.radio.run(1);
    }
    check(r.radio.selected == 1, "caught mid-visit");
    Access::disconnectWrites(r.backend);
    check(r.radio.selected == 0 && !r.radio.keyed, "disconnecting mid-visit leaves MAIN selected and unkeyed");
}

void testAudio()
{
    Rig r;
    std::vector<PcmFrame> out;
    double left = 0, right = 0;
    QObject::connect(&r.backend, &IRadioBackend::audioFrameReady, [&](const PcmFrame& f) {
        const QByteArray b = f.legacyStereo24();
        const auto* v = reinterpret_cast<const float*>(b.constData());
        for (qsizetype i = 0; i + 1 < b.size() / 4; i += 2) { left = std::max(left, std::abs((double)v[i]));
                                                             right = std::max(right, std::abs((double)v[i + 1])); }
    });
    const auto play = [&](double main, double sub) {
        static double phase = 0;
        left = right = 0;
        for (int n = 0; n < 30; ++n) {
            std::vector<float> pcm(960 * 2);
            for (int i = 0; i < 960; ++i, phase += 0.13) {
                pcm[i * 2] = static_cast<float>(main * std::sin(phase));
                pcm[i * 2 + 1] = static_cast<float>(sub * std::sin(phase));
            }
            if (n == 15) { left = right = 0; }
            Access::audio(r.backend, pcm);
        }
    };
    r.radio.watch = false;
    r.radio.run(100);
    play(0.5, 0.0);
    check(std::abs(left - 0.5) < 0.05 && std::abs(right - 0.5) < 0.05, "one band: MAIN plays in both ears");
    SliceAudioRequest quiet;
    quiet.field = SliceAudioRequest::Field::Mute; quiet.value = 1;
    r.backend.requestSliceAudio(0, quiet);
    play(0.5, 0.0);
    check(left < 0.01, "MAIN mutes with one panadapter open");
    quiet.value = 0;
    r.backend.requestSliceAudio(0, quiet);
    r.open();
    play(0.4, 0.0);
    check(left > 0.35, "MAIN plays with both open");
    play(0.0, 0.4);
    check(left > 0.35 && right > 0.35, "SUB plays");
    SliceAudioRequest a;
    a.field = SliceAudioRequest::Field::Mute; a.value = 1;
    r.backend.requestSliceAudio(1, a);
    play(0.0, 0.4);
    check(left < 0.01, "SUB mutes by itself");
    play(0.4, 0.0);
    check(left > 0.35, "MAIN still plays");
    a.value = 0; r.backend.requestSliceAudio(1, a);
    a.field = SliceAudioRequest::Field::Pan; a.value = 0; r.backend.requestSliceAudio(0, a);
    a.value = 100; r.backend.requestSliceAudio(1, a);
    play(0.4, 0.0);
    check(left > 0.35 && right < 0.01, "MAIN can go to the left ear");
    play(0.0, 0.4);
    check(right > 0.35 && left < 0.01, "SUB can go to the right ear");
    a.field = SliceAudioRequest::Field::Gain; a.value = 50; r.backend.requestSliceAudio(1, a);
    play(0.0, 0.4);
    check(std::abs(right - 0.2) < 0.03, "SUB volume is its own");
}

// The same radio behind the app's own model: panadapters, slices, band choice.
void testThroughRadioModel()
{
    RadioModel app;
    if (!app.rebuildBackendForTest(QStringLiteral("icom"))) { check(false, "model"); return; }
    auto& backend = static_cast<IcomCivBackend&>(*app.backend());
    FakeRadio radio;
    radio.backend = &backend;
    Access::prepare(backend, [&radio](std::span<const std::uint8_t> p) { radio.receive(p); });
    radio.run(1500);
    radio.sweep(0);
    check(app.slices().size() == 1 && app.panadapters().size() == 1, "one panadapter at connect");
    check(app.sliceHoldingBand(446.0) == nullptr, "one receiver: a band change is a retune");
    check(app.createPanadapter(), "the + button's request is accepted");
    radio.run(800);
    check(app.slices().size() == 2 && app.panadapters().size() == 2, "two panadapters with a slice each");
    SliceModel* main = app.slice(0);
    SliceModel* sub = app.slice(1);
    if (!main || !sub) { check(false, "slices"); return; }
    check(main->panId() != sub->panId() && main->isTxSlice() && !sub->isTxSlice(), "on their own panadapters, TX on MAIN");
    check(app.sliceHoldingBand(440.1) == sub && app.sliceHoldingBand(145.1) == main
          && app.sliceHoldingBand(1296.1) == nullptr, "each band finds its receiver");
    sub->setFrequency(446.05);
    main->setFrequency(145.05);
    radio.run(300);
    check(radio.band[1].hz == 446'050'000 && radio.band[0].hz == 145'050'000, "tuning each slice tunes its band");
    sub->setTxSlice(true);
    radio.run(100);
    check(main->isTxSlice() && !sub->isTxSlice(), "the TX mark stays on MAIN");
    check(app.removePanadapter(sub->panId()), "the second panadapter's close is accepted");
    radio.run(300);
    check(app.slices().size() == 1 && app.panadapters().size() == 1 && radio.selected == 0, "and it is gone");
    check(app.createPanadapter(), "opens again");
    radio.run(800);
    check(app.slices().size() == 2 && app.panadapters().size() == 2, "with both again");
}

// Packet needs DATA MOD on LAN, the radio's own microphone DATA OFF MOD on MIC.
void testAudioInputs()
{
    constexpr int kMic = 0;
    constexpr int kLan = 5;
    Rig r;
    Access::modInputs(r.backend, kMic, kLan, false, false);
    check(r.backend.packetAudioProblem().isEmpty() && r.warnings.empty(), "MIC for voice and LAN for data is right");
    Access::modInputs(r.backend, kMic, kMic, true, false);
    const QString why = r.backend.packetAudioProblem();
    check(why.contains(QLatin1String("DATA MOD is on MIC")) && why.contains(QLatin1String("to LAN")),
          "DATA MOD on MIC: packets would be empty, and it says so");
    r.warnings.clear();
    Access::modInputs(r.backend, kLan, kLan, false, false);
    check(r.warnings.size() == 1 && r.warnings.front().contains(QLatin1String("microphone is off")),
          "voice on LAN without PC Audio: the microphone is off, and it says so");
    Access::modInputs(r.backend, kLan, kLan, false, false);
    check(r.warnings.size() == 1, "once, not at every poll");
    r.warnings.clear();
    Access::modInputs(r.backend, kLan, kLan, false, true);
    check(r.warnings.empty(), "with PC Audio on the computer's sound is meant");
    Access::modInputs(r.backend, kLan, kLan, true, false);
    check(r.warnings.empty(), "nor while on packet");
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    TestSettingsProfile settings(QStringLiteral("icom-companion-sub"));
    testOpenTuneClose();
    testDualWatchAndSatellite();
    testScopeTurns();
    testCentering(false);
    testCentering(true);
    testSmoothAndSteady();
    testOverscan();
    testScreen();
    testCalm();
    testTransmit();
    testStress(0.0);
    testStress(0.02);
    testStress(0.05);
    testStress(0.15);
    testSwapOnRadio();
    testTransmitBand();
    testSilence();
    testAudio();
    testAudioInputs();
    testThroughRadioModel();
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
