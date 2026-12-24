#include "detector.h"

#include <algorithm>

namespace gm {

namespace {
constexpr double kBigStutterMs = 100;
constexpr double kFreezeMs = 500;
constexpr double kCooldownMs = 500;
constexpr size_t kFpsSeconds = 10;     // history used as "normal FPS"
constexpr size_t kMinFpsSeconds = 5;
constexpr double kFpsDropRatio = 0.65;
}  // namespace

const char* KindName(StutterKind kind) {
    switch (kind) {
        case StutterKind::Stutter: return "Stutter";
        case StutterKind::BigStutter: return "Big stutter";
        case StutterKind::Freeze: return "Freeze";
        case StutterKind::FpsDrop: return "FPS drop";
    }
    return "?";
}

void Detector::Reset() {
    historyCount_ = historyNext_ = 0;
    normalMs_ = fps_ = 0;
    lastTick_ = cooldownUntil_ = secondStart_ = 0;
    secondFrames_ = 0;
    secondLostMs_ = secondPresentMs_ = lastReportedMs_ = 0;
    recentFps_.clear();
}

std::optional<Stutter> Detector::OnFrame(uint64_t tick, uint32_t threadId, uint64_t presentCallTicks) {
    if (lastTick_ == 0 || tick <= lastTick_) {
        if (lastTick_ == 0) lastTick_ = secondStart_ = tick;
        return std::nullopt;
    }
    const uint64_t previous = lastTick_;
    const double frameMs = static_cast<double>(tick - previous) / ticksPerMs_;
    const double presentMs = static_cast<double>(presentCallTicks) / ticksPerMs_;
    lastTick_ = tick;
    ++frames_;
    ++secondFrames_;
    secondPresentMs_ += presentMs;

    // The 90th percentile, not the average: frame generation shows several frames in a quick burst
    // followed by a longer gap, and that repeating gap must count as normal.
    std::optional<Stutter> found;
    const double limit = (std::max)(normalMs_ * spikeMultiplier_, normalMs_ + minExtraMs_);
    if (historyCount_ >= kMinHistory && frameMs > limit) {
        secondLostMs_ += frameMs - normalMs_;
        if (tick >= cooldownUntil_ || frameMs > lastReportedMs_ * 2) {
            Stutter s;
            s.kind = frameMs >= kFreezeMs       ? StutterKind::Freeze
                     : frameMs >= kBigStutterMs ? StutterKind::BigStutter
                                                : StutterKind::Stutter;
            s.startTick = previous;
            s.endTick = tick;
            s.frameMs = frameMs;
            s.normalMs = normalMs_;
            s.excessMs = frameMs - normalMs_;
            s.fps = fps_;
            s.presentCallMs = (std::min)(presentMs, frameMs);
            s.threadId = threadId;
            found = s;
            cooldownUntil_ = tick + static_cast<uint64_t>(kCooldownMs * ticksPerMs_);
            lastReportedMs_ = frameMs;
        } else {
            ++suppressed_;
        }
    }

    history_[historyNext_] = static_cast<float>(frameMs);
    historyNext_ = (historyNext_ + 1) % kHistory;
    historyCount_ = (std::min)(historyCount_ + 1, kHistory);
    if (historyCount_ >= kMinHistory && (frames_ % 16 == 0 || normalMs_ == 0)) {
        std::array<float, kHistory> sorted = history_;
        const auto rank = sorted.begin() + historyCount_ * 9 / 10;
        std::nth_element(sorted.begin(), rank, sorted.begin() + historyCount_);
        normalMs_ = *rank;
    }

    if (static_cast<double>(tick - secondStart_) >= 1000 * ticksPerMs_) {
        std::optional<Stutter> drop = CloseSecond(tick, threadId);
        if (!found) found = drop;
    }
    return found;
}

std::optional<Stutter> Detector::CloseSecond(uint64_t tick, uint32_t threadId) {
    const double elapsedMs = static_cast<double>(tick - secondStart_) / ticksPerMs_;
    fps_ = secondFrames_ * 1000.0 / elapsedMs;

    std::optional<Stutter> found;
    // A second that already contains a reported stutter is not also an FPS drop.
    const bool explained = secondLostMs_ > elapsedMs * 0.2;
    if (recentFps_.size() >= kMinFpsSeconds && !explained) {
        std::vector<double> sorted = recentFps_;
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        const double normalFps = sorted[sorted.size() / 2];
        if (fps_ < normalFps * kFpsDropRatio) {
            Stutter s;
            s.kind = StutterKind::FpsDrop;
            s.startTick = secondStart_;
            s.endTick = tick;
            s.frameMs = elapsedMs / secondFrames_;
            s.normalMs = 1000.0 / normalFps;
            s.excessMs = elapsedMs * (1 - fps_ / normalFps);
            s.fps = fps_;
            s.presentCallMs = (std::min)(secondPresentMs_, elapsedMs);
            s.threadId = threadId;
            found = s;
            recentFps_.clear();  // the new level becomes normal, so one drop is reported once
        }
    }
    if (!explained) {
        if (recentFps_.size() == kFpsSeconds) recentFps_.erase(recentFps_.begin());
        recentFps_.push_back(fps_);
    }
    secondStart_ = tick;
    secondFrames_ = 0;
    secondLostMs_ = secondPresentMs_ = 0;
    return found;
}

}  // namespace gm
