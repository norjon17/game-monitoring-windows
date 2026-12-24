// Ties everything together: finds the game, reads frame and kernel events, reports stutters.
//
// Threads: Tick/OnForeground run on the main thread, OnFrameEvent on the frame reader thread and
// OnKernelEvent on the kernel reader thread. The ring and the name table belong to the kernel
// thread while the kernel session runs, and to the main thread before and after that.
#pragma once
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "../common/common.h"
#include "analyzer.h"
#include "detector.h"
#include "names.h"
#include "trace_session.h"

namespace gm {

inline constexpr wchar_t kFrameSessionName[] = L"GameMonitor-Frames";
inline constexpr wchar_t kKernelSessionName[] = L"GameMonitor-Kernel";

class Monitor {
public:
    Monitor(const Config& config, const CpuPlacement& cpus);
    ~Monitor() { Stop(); }

    bool Start();  // false if Windows refused the frame trace; Error() says why
    void Stop();
    void Tick();   // once per second
    void OnForeground(HWND window);

    void FillStatus(SharedStatus& status);
    const std::string& Error() const { return error_; }

private:
    // One swap chain (or kernel present source) of the game.
    struct Stream {
        uint64_t key = 0;
        bool kernel = false;
        uint32_t framesThisSecond = 0;
        uint32_t framesLastSecond = 0;
        uint32_t presentThread = 0;
        uint64_t presentStart = 0;  // 0 = no Present() call in progress
        uint64_t lastPresentTicks = 0;
    };
    struct FocusChange {
        uint64_t tick;
        uint32_t pid;
    };
    // DirectX frames also appear as kernel presents, so the two must not be added together.
    struct FrameCount {
        uint32_t api = 0;
        uint32_t kernel = 0;
    };
    struct Pending {
        Stutter stutter;
        uint32_t focusPid;
    };

    // Frame reader thread
    static void WINAPI FrameCallback(PEVENT_RECORD event);
    void OnFrameEvent(const EVENT_RECORD& event);
    void OnGameFrame(uint64_t tick, uint32_t thread, uint64_t key, bool kernel);
    void ChooseStream();
    void OnStutter(const Stutter& stutter);

    // Kernel reader thread
    static void WINAPI KernelCallback(PEVENT_RECORD event);
    void OnKernelEvent(const EVENT_RECORD& event);
    void OnProcessEvent(const EVENT_RECORD& event);
    void ReportPending(uint64_t recordedUntil);
    void Report(const Pending& pending);

    // Main thread
    void FindGame();
    void SetGame(uint32_t pid, HWND window, const std::string& name, const char* why);
    void ReleaseGame(const char* why);
    void StartKernelTrace();
    void StopKernelTrace();
    void CheckTraces();
    void LogHeartbeat();
    void LogPresenters();
    void LogMemoryUsers();
    double FramesPerSecond(uint32_t pid) const;
    const std::string& CachedName(uint32_t pid);
    void MeasureSelf();

    const Config config_;
    const CpuPlacement cpus_;
    const double ticksPerMs_;
    std::string error_;
    TraceSession frameTrace_;
    TraceSession kernelTrace_;

    // Set by the main thread, read by the others
    std::atomic<uint32_t> gamePid_{0};
    std::atomic<uint64_t> quietUntil_{0};  // ignore stutters until then (game just found)

    // Frame reader thread only
    uint32_t streamsPid_ = 0;
    std::vector<Stream> streams_;
    size_t mainStream_ = 0;
    uint64_t streamSecond_ = 0;
    Detector detector_;

    // Kernel reader thread only (see top of file)
    std::unique_ptr<RecordRing> ring_;
    std::unique_ptr<NameTable> names_;
    uint64_t kernelStart_ = 0;
    bool listsLogged_ = false;

    // Shared between threads
    std::mutex lock_;
    std::unordered_map<uint32_t, FrameCount> frameCounts_;  // pid -> frames since the last Tick
    std::deque<FocusChange> focus_;
    std::deque<Pending> pending_;
    std::map<std::string, uint32_t> causeCounts_;
    std::atomic<uint64_t> nextPendingEnd_{UINT64_MAX};
    std::atomic<float> fps_{0};
    std::atomic<float> normalMs_{0};
    std::atomic<uint64_t> frames_{0};
    std::atomic<uint32_t> stutters_{0};
    std::atomic<uint32_t> ignoredStutters_{0};
    std::atomic<uint64_t> kernelEvents_{0};
    std::atomic<uint64_t> samplesOnEfficiency_{0};
    std::atomic<uint64_t> samplesTotal_{0};

    // Main thread only
    std::string gameName_;
    HANDLE gameProcess_ = nullptr;
    uint64_t gameSince_ = 0;
    int ticksWithoutFrames_ = 0;
    bool memoryUsersLogged_ = false;
    std::deque<std::unordered_map<uint32_t, FrameCount>> recentCounts_;  // last 3 ticks
    std::unordered_map<uint32_t, std::string> nameCache_;
    uint32_t candidatePid_ = 0;
    int candidateTicks_ = 0;
    std::string lastPresenters_;
    uint64_t lastHeartbeat_ = 0;
    uint64_t lastPresenterLog_ = 0;
    uint64_t kernelEventsAtHeartbeat_ = 0;
    int traceRestarts_ = 0;
    uint64_t selfCpuTime_ = 0;
    uint64_t selfCpuAt_ = 0;
    double selfCpuPercent_ = 0;
    double selfCpuPeak_ = 0;
    double selfMemoryMb_ = 0;
};

}  // namespace gm
