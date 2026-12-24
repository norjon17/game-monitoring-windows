// Finds stutters, freezes and FPS drops in a stream of frame times. No Windows calls.
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace gm {

enum class StutterKind { Stutter, BigStutter, Freeze, FpsDrop };
const char* KindName(StutterKind kind);

struct Stutter {
    StutterKind kind = StutterKind::Stutter;
    uint64_t startTick = 0;    // previous frame
    uint64_t endTick = 0;      // late frame
    double frameMs = 0;        // how long the late frame took (FpsDrop: average frame time)
    double normalMs = 0;       // what this game normally needs
    double excessMs = 0;       // time lost compared with normal
    double fps = 0;
    double presentCallMs = 0;  // time spent inside Present(), i.e. waiting for the GPU or display
    uint32_t threadId = 0;     // thread that draws the frames
};

class Detector {
public:
    Detector(double spikeMultiplier, double minExtraMs, double ticksPerMs)
        : spikeMultiplier_(spikeMultiplier), minExtraMs_(minExtraMs), ticksPerMs_(ticksPerMs) {}

    // `presentCallTicks` is the duration of the previous frame's Present() call, 0 if unknown.
    std::optional<Stutter> OnFrame(uint64_t tick, uint32_t threadId, uint64_t presentCallTicks);
    void Reset();

    double Fps() const { return fps_; }
    double NormalMs() const { return normalMs_; }
    uint64_t Frames() const { return frames_; }
    uint64_t Suppressed() const { return suppressed_; }  // stutters right after another one

private:
    static constexpr size_t kHistory = 128;
    static constexpr size_t kMinHistory = 60;

    std::optional<Stutter> CloseSecond(uint64_t tick, uint32_t threadId);

    const double spikeMultiplier_;
    const double minExtraMs_;
    const double ticksPerMs_;

    std::array<float, kHistory> history_{};
    size_t historyCount_ = 0;
    size_t historyNext_ = 0;
    double normalMs_ = 0;  // 90th percentile of recent frame times
    uint64_t lastTick_ = 0;
    uint64_t frames_ = 0;
    uint64_t suppressed_ = 0;
    uint64_t cooldownUntil_ = 0;
    double lastReportedMs_ = 0;

    uint64_t secondStart_ = 0;
    uint32_t secondFrames_ = 0;
    double secondLostMs_ = 0;       // part of this second already explained by single stutters
    double secondPresentMs_ = 0;
    std::vector<double> recentFps_;
    double fps_ = 0;
};

}  // namespace gm
