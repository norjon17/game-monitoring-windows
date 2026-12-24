// Checks the detector and the analyzer with made-up frames and kernel events.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>

#include "../src/monitor/analyzer.h"
#include "../src/monitor/detector.h"

using namespace gm;

namespace {

int g_failed = 0, g_checked = 0;
#define CHECK(condition)                                                    \
    do {                                                                    \
        ++g_checked;                                                        \
        if (!(condition)) {                                                 \
            ++g_failed;                                                     \
            printf("  FAILED %s:%d  %s\n", __func__, __LINE__, #condition); \
        }                                                                   \
    } while (0)

constexpr double kTicksPerMs = 10000;  // 10 MHz, as on most PCs
uint64_t Ms(double ms) { return static_cast<uint64_t>(ms * kTicksPerMs); }

// ---- Detector ----

struct FrameFeed {
    Detector detector{1.8, 8.0, kTicksPerMs};
    uint64_t now = Ms(1000);
    std::vector<Stutter> found;
    void Frame(double ms, double presentMs = 0) {
        now += Ms(ms);
        if (const auto s = detector.OnFrame(now, 7, Ms(presentMs))) found.push_back(*s);
    }
    void Steady(double ms, double seconds) {
        for (double t = 0; t < seconds * 1000; t += ms) Frame(ms);
    }
    int Count(StutterKind kind) const {
        int count = 0;
        for (const Stutter& s : found) count += s.kind == kind;
        return count;
    }
};

void SteadyFramesAreFine() {
    for (double ms : {33.3, 16.67, 6.94, 4.17, 2.0}) {
        FrameFeed feed;
        feed.Steady(ms, 20);
        CHECK(feed.found.empty());
        CHECK(std::fabs(feed.detector.Fps() - 1000 / ms) < 1000 / ms * 0.05);
    }
}

void NormalJitterIsFine() {
    FrameFeed feed;
    for (int i = 0; i < 3000; ++i) feed.Frame(6.94 * (1 + 0.25 * std::sin(i * 1.7)));
    CHECK(feed.found.empty());
}

void SpikesAreClassified() {
    FrameFeed feed;
    feed.Steady(16.67, 5);
    feed.Frame(33.34);  // one missed refresh at 60 Hz
    feed.Steady(16.67, 2);
    feed.Frame(150, 90);
    feed.Steady(16.67, 2);
    feed.Frame(700);
    feed.Steady(16.67, 2);
    CHECK(feed.found.size() == 3);
    if (feed.found.size() != 3) return;
    CHECK(feed.found[0].kind == StutterKind::Stutter);
    CHECK(feed.found[1].kind == StutterKind::BigStutter);
    CHECK(std::fabs(feed.found[1].frameMs - 150) < 0.1);
    CHECK(std::fabs(feed.found[1].normalMs - 16.67) < 0.1);
    CHECK(std::fabs(feed.found[1].presentCallMs - 90) < 0.1);
    CHECK(feed.found[2].kind == StutterKind::Freeze);
}

void FrameGenerationBurstsAreNormal() {
    FrameFeed feed;
    for (int i = 0; i < 800; ++i) feed.Frame(i % 4 == 3 ? 22 : 0.8);
    CHECK(feed.found.empty());
    feed.Frame(120);
    CHECK(feed.found.size() == 1);
}

void FpsDropIsReportedOnce() {
    FrameFeed feed;
    feed.Steady(6.94, 12);
    feed.Steady(16.67, 20);
    CHECK(feed.Count(StutterKind::FpsDrop) == 1);
    CHECK(feed.found.size() <= 2);
    for (const Stutter& s : feed.found) {
        if (s.kind == StutterKind::FpsDrop) CHECK(s.fps < 75 && s.excessMs > 300);
    }
}

void StutterBurstIsNotSpam() {
    FrameFeed feed;
    feed.Steady(10, 5);
    for (int i = 0; i < 5; ++i) feed.Frame(40);
    CHECK(feed.found.size() == 1);
    CHECK(feed.detector.Suppressed() == 4);
    feed.Frame(300);  // much worse than the first: must not be hidden
    CHECK(feed.found.size() == 2);
}

// ---- Analyzer ----

constexpr uint32_t kGame = 100, kChrome = 200, kDefender = 300;
constexpr uint32_t kDraw = 1001, kWorker = 1002, kChromeThread = 2001, kDefenderThread = 3001, kSystemThread = 44;
constexpr uint8_t kStateReady = 1, kStateWaiting = 5, kPreempted = 32, kUserRequest = 6;
constexpr uint64_t kGpuDriver = 0xFFFFF80010000000;

class TestNames : public NameSource {
public:
    uint32_t ProcessOfThread(uint32_t thread) const override {
        return thread >= kDraw && thread <= kDraw + 9 ? kGame
               : thread == kSystemThread            ? 4
               : thread == kChromeThread            ? kChrome
               : thread == kDefenderThread          ? kDefender
                                                    : 0;
    }
    std::string ThreadName(uint32_t thread) const override { return thread == kWorker ? "Worker #3" : ""; }
    std::string ProcessName(uint32_t pid) const override {
        return pid == kChrome ? "chrome.exe" : pid == kDefender ? "MsMpEng.exe" : "game.exe";
    }
    std::string DriverAt(uint64_t address) const override {
        return address == kGpuDriver ? "nvlddmkm.sys" : "ntoskrnl.exe";
    }
};

// The late frame lasts from 1000 to 1100 ms; 10 ms is normal, so 90 ms were lost.
struct Scene {
    RecordRing ring{4096};
    AnalysisInput input;
    Scene() {
        input.stutter = {StutterKind::BigStutter, Ms(1000), Ms(1100), 100, 10, 90, 100, 0, kDraw};
        input.gamePid = kGame;
        input.cpuCount = 4;
        input.ticksPerMs = kTicksPerMs;
        for (uint16_t cpu = 0; cpu < 4; ++cpu) Run(100, cpu, 0, 0, false);
    }
    // From `at` on, `thread` runs on `cpu` instead of `old`.
    void Run(double at, uint16_t cpu, uint32_t thread, uint32_t old, bool oldPushedOff) {
        ring.Push(Record::Switch(Ms(at), cpu, thread, old, oldPushedOff ? kStateReady : kStateWaiting,
                                 oldPushedOff ? kPreempted : kUserRequest));
    }
    void Timed(RecordType type, double from, double to, uint64_t b, uint16_t cpu = 0) {
        ring.Push({Ms(to), b, static_cast<uint32_t>(Ms(to - from)), cpu, type});
    }
    Analysis Go() {
        Run(1200, 3, 0, 0, false);  // recording went on after the stutter
        return Analyze(ring, input, TestNames());
    }
};

uint64_t Io(uint32_t thread, uint64_t bytes) { return thread | bytes << 32; }

bool Near(double value, double expected) { return std::fabs(value - expected) < 0.5; }

void ProgramPushesGameOff() {
    Scene scene;
    scene.Run(990, 0, kDraw, 0, false);
    scene.Run(1005, 0, kChromeThread, kDraw, true);
    scene.Run(1095, 0, kDraw, kChromeThread, false);
    const Analysis a = scene.Go();
    CHECK(a.causes[0].type == CauseType::OtherProgramCpu);
    CHECK(a.causes[0].culprit == "chrome.exe");
    CHECK(Near(a.causes[0].explainedMs, 90));
    CHECK(a.causes[0].confidence > 0.85);
    CHECK(a.coverage > 0.99);
}

void GameWakesUpButCoreIsTaken() {
    Scene scene;
    scene.Run(990, 0, kDraw, 0, false);
    scene.Run(1002, 0, kChromeThread, kDraw, false);  // the game was only sleeping
    scene.ring.Push({Ms(1010), 0, kDraw, 1, RecordType::Ready});
    scene.Run(1096, 0, kDraw, kChromeThread, true);
    const Analysis a = scene.Go();
    CHECK(a.causes[0].culprit == "chrome.exe");
    CHECK(Near(a.causes[0].explainedMs, 86));
}

void GameStillWaitingWhenTheWindowEnds() {
    Scene scene;
    scene.input.stutter.kind = StutterKind::FpsDrop;
    scene.Run(990, 0, kDraw, 0, false);
    scene.Run(1020, 0, kChromeThread, kDraw, true);
    const Analysis a = scene.Go();
    CHECK(a.causes[0].culprit == "chrome.exe");
    CHECK(Near(a.causes[0].explainedMs, 80));
}

void BusyProgramOnAnotherCoreIsNotBlamed() {
    Scene scene;
    scene.Run(900, 1, kChromeThread, 0, false);  // busy all the time, but not in the way
    scene.Run(990, 0, kDraw, 0, false);
    const Analysis a = scene.Go();
    CHECK(a.causes[0].type == CauseType::GameCpu);
    for (const Cause& c : a.causes) CHECK(c.culprit != "chrome.exe");
}

void GameOwnThreadsAreNotBlamedOnOthers() {
    Scene scene;
    scene.Run(990, 0, kDraw, 0, false);
    scene.Run(1005, 0, kWorker, kDraw, true);
    scene.Run(1095, 0, kDraw, kWorker, false);
    const Analysis a = scene.Go();
    for (const Cause& c : a.causes) CHECK(c.type != CauseType::OtherProgramCpu);
}

void DriverBlocksCore() {
    Scene scene;
    scene.Run(990, 0, kDraw, 0, false);
    scene.Timed(RecordType::Dpc, 1010, 1090, kGpuDriver);
    const Analysis a = scene.Go();
    CHECK(a.causes[0].type == CauseType::Driver);
    CHECK(a.causes[0].culprit == "nvlddmkm.sys");
    CHECK(Near(a.causes[0].explainedMs, 80));
}

void TinyInterruptsDoNotMatter() {
    Scene scene;
    scene.Run(990, 0, kDraw, 0, false);
    for (int i = 0; i < 90; ++i) scene.Timed(RecordType::Dpc, 1000 + i, 1000.05 + i, kGpuDriver);
    CHECK(scene.Go().causes[0].type == CauseType::GameCpu);
}

void DiskWaits() {
    const auto build = [](Scene& scene, uint64_t otherBytes) {
        scene.Run(990, 0, kDraw, 0, false);
        scene.Run(1005, 0, 0, kDraw, false);
        if (otherBytes) scene.Timed(RecordType::DiskRead, 900, 1050, Io(kDefenderThread, otherBytes));
        scene.Timed(RecordType::HardFault, 1005, 1094, Io(kDraw, 65536));
        scene.Run(1094, 0, kDraw, 0, false);
    };
    Scene busyDisk, ownFiles, fullMemory;
    build(busyDisk, 80 << 20);
    build(ownFiles, 0);
    build(fullMemory, 0);
    fullMemory.input.freeMemoryPercent = 3;
    const Analysis other = busyDisk.Go(), own = ownFiles.Go(), memory = fullMemory.Go();
    CHECK(other.causes[0].type == CauseType::OtherProgramDisk);
    CHECK(other.causes[0].culprit == "MsMpEng.exe");
    CHECK(own.causes[0].type == CauseType::GameDisk);
    CHECK(memory.causes[0].type == CauseType::LowMemory);
}

bool Mentions(const Analysis& a, const char* text) {
    for (const std::string& line : a.evidence) {
        if (line.find(text) != std::string::npos) return true;
    }
    return false;
}

void ThreadThatIsAlwaysBusyProvesNothing() {
    Scene scene;
    scene.Run(300, 0, kDraw, 0, false);
    const Analysis a = scene.Go();
    CHECK(a.causes[0].type == CauseType::Unknown);
    CHECK(a.causes[0].culprit == "unknown");
}

void SuddenlyBusyThreadIsNamed() {
    Scene scene;
    scene.Run(995, 1, kWorker, 0, false);
    const Analysis a = scene.Go();
    CHECK(a.causes[0].type == CauseType::GameCpu);
    CHECK(a.causes[0].culprit == "game (Worker busy)");  // without the number
    CHECK(a.causes[0].text.find("Worker #3") != std::string::npos);
    CHECK(Mentions(a, "Worker #3 100% (before: 1%)"));
}

void GameUsingAllCoresIsReported() {
    Scene scene;
    for (uint16_t cpu = 0; cpu < 3; ++cpu) scene.Run(995, cpu, kDraw + cpu, 0, false);
    const Analysis a = scene.Go();
    CHECK(a.causes[0].culprit == "game (using the whole CPU)");
    CHECK(a.causes[0].confidence >= 0.7);
}

void LoadingIsReported() {
    Scene reading, writing;
    reading.Timed(RecordType::DiskRead, 1005, 1080, Io(kSystemThread, 40 << 20));
    writing.Timed(RecordType::DiskWrite, 1005, 1080, Io(kSystemThread, 40 << 20));
    CHECK(reading.Go().causes[0].type == CauseType::GameLoading);
    CHECK(writing.Go().causes[0].type == CauseType::Unknown);
}

void WindowsItselfIsNotBlamedForTheDisk() {
    Scene scene;
    scene.Timed(RecordType::DiskWrite, 900, 1050, Io(kSystemThread, 80 << 20));
    scene.Timed(RecordType::HardFault, 1005, 1094, Io(kDraw, 65536));
    for (const Cause& c : scene.Go().causes) CHECK(c.type != CauseType::OtherProgramDisk);
}

void StartedProgramsShowTheirParent() {
    Scene scene;
    scene.ring.Push({Ms(1010), kDefender, kChrome, 0, RecordType::ProcessStart});
    CHECK(Mentions(scene.Go(), "chrome.exe (started by MsMpEng.exe)"));
}

void GpuWait() {
    Scene scene;
    scene.Run(990, 0, kDraw, 0, false);
    scene.Run(1005, 0, 0, kDraw, false);
    scene.input.stutter.presentCallMs = 88;
    CHECK(scene.Go().causes[0].type == CauseType::GpuWait);
}

void FocusChangeWins() {
    Scene scene;
    scene.Run(990, 0, kDraw, 0, false);
    scene.input.focusPid = kChrome;
    const Analysis a = scene.Go();
    CHECK(a.causes[0].type == CauseType::FocusChange);
    CHECK(a.causes[0].culprit == "chrome.exe");
}

void NoDataIsAdmitted() {
    Scene scene;
    const RecordRing empty(1);
    const Analysis a = Analyze(empty, scene.input, TestNames());
    CHECK(a.causes.size() == 1);
    CHECK(a.causes[0].type == CauseType::Unknown);
    CHECK(a.coverage == 0);
}

void RingKeepsNewest() {
    RecordRing ring(4);
    for (uint64_t i = 1; i <= 6; ++i) ring.Push({i, 0, 0, 0, RecordType::Ready});
    CHECK(ring.Size() == 4);
    CHECK(ring[0].tick == 3);
    CHECK(ring[3].tick == 6);
}

void FullBufferIsFast() {
    RecordRing ring(512 * 1024);
    // 150,000 thread switches per second over 20 cores
    for (uint32_t i = 0; i < 600000; ++i) {
        const auto cpu = static_cast<uint16_t>(i % 20);
        const uint32_t threads[] = {kDraw, kWorker, kChromeThread, 0, kDefenderThread};
        ring.Push(Record::Switch(i * 66ull, cpu, threads[(i / 20 + 1) % 5], threads[i / 20 % 5],
                                 i % 3 ? kStateWaiting : kStateReady, kPreempted));
    }
    AnalysisInput input;
    input.stutter = {StutterKind::FpsDrop, 600000 * 66ull - Ms(1000), 600000 * 66ull, 20, 10, 500, 50, 0, kDraw};
    input.gamePid = kGame;
    input.cpuCount = 20;
    input.ticksPerMs = kTicksPerMs;
    const auto began = std::chrono::steady_clock::now();
    const Analysis a = Analyze(ring, input, TestNames());
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    printf("  analysis of a full 1 second window: %.1f ms\n", ms);
    CHECK(!a.causes.empty());
    CHECK(ms < 250);
}

}  // namespace

int main() {
    SteadyFramesAreFine();
    NormalJitterIsFine();
    SpikesAreClassified();
    FrameGenerationBurstsAreNormal();
    FpsDropIsReportedOnce();
    StutterBurstIsNotSpam();
    ProgramPushesGameOff();
    GameWakesUpButCoreIsTaken();
    GameStillWaitingWhenTheWindowEnds();
    BusyProgramOnAnotherCoreIsNotBlamed();
    GameOwnThreadsAreNotBlamedOnOthers();
    DriverBlocksCore();
    TinyInterruptsDoNotMatter();
    DiskWaits();
    ThreadThatIsAlwaysBusyProvesNothing();
    SuddenlyBusyThreadIsNamed();
    GameUsingAllCoresIsReported();
    LoadingIsReported();
    WindowsItselfIsNotBlamedForTheDisk();
    StartedProgramsShowTheirParent();
    GpuWait();
    FocusChangeWins();
    NoDataIsAdmitted();
    RingKeepsNewest();
    FullBufferIsFast();
    printf("%d checks, %d failed\n", g_checked, g_failed);
    return g_failed ? 1 : 0;
}
