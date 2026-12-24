#include "monitor.h"

#include <psapi.h>

#include <algorithm>

namespace gm {

namespace {

// Provider ids and event ids: checked against PresentMon and the manifests in Windows 11.
constexpr GUID kDxgi = {0xCA11C036, 0x0102, 0x4A2D, {0xA6, 0xAD, 0xF0, 0x3C, 0xFE, 0xD5, 0xD3, 0xC9}};
constexpr GUID kD3d9 = {0x783ACA0A, 0x790E, 0x4D7F, {0x84, 0x51, 0xAA, 0x85, 0x05, 0x11, 0xC6, 0xB9}};
constexpr GUID kDxgKrnl = {0x802EC45A, 0x1E99, 0x4B83, {0x99, 0x20, 0x87, 0xC9, 0x82, 0x77, 0xBA, 0x9D}};
constexpr USHORT kDxgiPresentStart = 42, kDxgiPresentStop = 43;
constexpr USHORT kDxgiPresentMpoStart = 55, kDxgiPresentMpoStop = 56;
constexpr USHORT kD3d9PresentStart = 1, kD3d9PresentStop = 2;
constexpr USHORT kKernelPresent = 184;
constexpr uint32_t kDxgiPresentTest = 1;  // DXGI_PRESENT_TEST: asks a question, shows no frame

// Kernel event classes: layouts checked against root\wmi on Windows 11.
constexpr GUID kThreadClass = {0x3D6FA8D1, 0xFE05, 0x11D0, {0x9D, 0xDA, 0x00, 0xC0, 0x4F, 0xD7, 0xBA, 0x7C}};
constexpr GUID kProcessClass = {0x3D6FA8D0, 0xFE05, 0x11D0, {0x9D, 0xDA, 0x00, 0xC0, 0x4F, 0xD7, 0xBA, 0x7C}};
constexpr GUID kPerfInfoClass = {0xCE1DBFB4, 0x137E, 0x4DA6, {0x87, 0xB0, 0x3F, 0x59, 0xAA, 0x10, 0x2C, 0xBC}};
constexpr GUID kDiskClass = {0x3D6FA8D4, 0xFE05, 0x11D0, {0x9D, 0xDA, 0x00, 0xC0, 0x4F, 0xD7, 0xBA, 0x7C}};
constexpr GUID kPageFaultClass = {0x3D6FA8D3, 0xFE05, 0x11D0, {0x9D, 0xDA, 0x00, 0xC0, 0x4F, 0xD7, 0xBA, 0x7C}};
constexpr ULONG kKernelFlags = EVENT_TRACE_FLAG_PROCESS | EVENT_TRACE_FLAG_THREAD |
                               EVENT_TRACE_FLAG_CSWITCH | EVENT_TRACE_FLAG_DISPATCHER |
                               EVENT_TRACE_FLAG_DPC | EVENT_TRACE_FLAG_INTERRUPT |
                               EVENT_TRACE_FLAG_DISK_IO | EVENT_TRACE_FLAG_MEMORY_HARD_FAULTS;

constexpr size_t kRingRecords = 512 * 1024;  // 12 MB, several seconds of a busy game
constexpr double kGameFps = 20;              // slower than this is not treated as a game
constexpr int kTicksFullscreen = 3;
constexpr int kTicksWindowed = 10;
constexpr int kReleaseTicks = 30;
constexpr double kSettleMs = 3000;
constexpr double kIgnoreInterruptMs = 0.01;  // tiny interrupts are constant and harmless
constexpr double kAfterStutterMs = 5;
constexpr uint64_t kHeartbeatSeconds = 60;
constexpr int kMaxTraceRestarts = 5;

template <typename T>
T ReadAt(const EVENT_RECORD& event, size_t offset) {
    T value{};
    if (offset + sizeof(T) <= event.UserDataLength) {
        memcpy(&value, static_cast<const BYTE*>(event.UserData) + offset, sizeof(T));
    }
    return value;
}

// Zero-terminated UTF-16 text inside an event. Tabs would break the results file.
std::string ReadText(const EVENT_RECORD& event, size_t offset) {
    std::wstring text;
    for (; offset + sizeof(wchar_t) <= event.UserDataLength; offset += sizeof(wchar_t)) {
        const wchar_t c = ReadAt<wchar_t>(event, offset);
        if (!c) break;
        text += c < L' ' ? L' ' : c;
    }
    return Utf8(text);
}

// The first visible window with a title, or null.
HWND WindowOf(uint32_t pid) {
    struct Search { DWORD pid; HWND found; } search{pid, nullptr};
    EnumWindows([](HWND window, LPARAM parameter) -> BOOL {
        auto& s = *reinterpret_cast<Search*>(parameter);
        DWORD owner = 0;
        GetWindowThreadProcessId(window, &owner);
        if (owner != s.pid || !IsWindowVisible(window) || !GetWindowTextLengthW(window)) return TRUE;
        s.found = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

// "Wuthering Waves (Client-Win64-Shipping.exe)": many games have a file name that says nothing.
std::string GameLabel(HWND window, const std::string& exe) {
    wchar_t title[64]{};
    if (window) GetWindowTextW(window, title, ARRAYSIZE(title));
    for (wchar_t& c : title) {
        if (c && c < L' ') c = L' ';
    }
    std::string text = Utf8(title);
    while (!text.empty() && text.back() == ' ') text.pop_back();
    text.erase(0, text.find_first_not_of(' '));
    return text.empty() || ToLower(text) == ToLower(exe) ? exe : text + " (" + exe + ")";
}

bool CoversScreen(HWND window) {
    RECT rect;
    MONITORINFO monitor{sizeof(monitor)};
    return GetWindowRect(window, &rect) &&
           GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor) &&
           rect.left <= monitor.rcMonitor.left && rect.top <= monitor.rcMonitor.top &&
           rect.right >= monitor.rcMonitor.right && rect.bottom >= monitor.rcMonitor.bottom;
}

}  // namespace

Monitor::Monitor(const Config& config, const CpuPlacement& cpus)
    : config_(config),
      cpus_(cpus),
      ticksPerMs_(static_cast<double>(QpcFrequency()) / 1000.0),
      detector_(config.spikeMultiplier, config.minExtraMs, ticksPerMs_) {}

bool Monitor::Start() {
    TraceSession::Options options{kFrameSessionName};
    options.minBuffers = static_cast<ULONG>(cpus_.logicalCpus) * 2;
    options.maxBuffers = options.minBuffers * 2;
    ULONG status = frameTrace_.Start(options);
    if (status == ERROR_SUCCESS) {
        const ULONG dxgi = frameTrace_.Enable(
            kDxgi, 0x2, {kDxgiPresentStart, kDxgiPresentStop, kDxgiPresentMpoStart, kDxgiPresentMpoStop});
        const ULONG d3d9 = frameTrace_.Enable(kD3d9, 0x2, {kD3d9PresentStart, kD3d9PresentStop});
        const ULONG kernel = frameTrace_.Enable(kDxgKrnl, 0x8000001, {kKernelPresent});
        const bool ok = dxgi == ERROR_SUCCESS && d3d9 == ERROR_SUCCESS && kernel == ERROR_SUCCESS;
        Log(ok ? LogLevel::Info : LogLevel::Error, "trace",
            "frame events: DirectX 10-12 %s, DirectX 9 %s, Vulkan/OpenGL %s", ErrorText(dxgi).c_str(),
            ErrorText(d3d9).c_str(), ErrorText(kernel).c_str());
        status = frameTrace_.Read(FrameCallback, this);
    }
    if (status != ERROR_SUCCESS) {
        error_ = "Windows refused the frame trace: " + ErrorText(status);
        frameTrace_.Stop();
        return false;
    }
    OnForeground(GetForegroundWindow());
    lastHeartbeat_ = lastPresenterLog_ = QpcNow();
    MeasureSelf();
    return true;
}

void Monitor::Stop() {
    if (gamePid_) ReleaseGame("monitor is stopping");
    frameTrace_.Stop();
}

// ---- Frame reader thread ---------------------------------------------------

void WINAPI Monitor::FrameCallback(PEVENT_RECORD event) {
    static_cast<Monitor*>(event->UserContext)->OnFrameEvent(*event);
}

void Monitor::OnFrameEvent(const EVENT_RECORD& event) {
    const EVENT_HEADER& header = event.EventHeader;
    const USHORT id = header.EventDescriptor.Id;
    const bool dxgi = IsEqualGUID(header.ProviderId, kDxgi);
    const bool d3d9 = !dxgi && IsEqualGUID(header.ProviderId, kD3d9);
    const bool kernel = !dxgi && !d3d9 && IsEqualGUID(header.ProviderId, kDxgKrnl);
    const uint64_t tick = static_cast<uint64_t>(header.TimeStamp.QuadPart);
    const uint32_t game = gamePid_;

    if (streamsPid_ != game) {
        streamsPid_ = game;
        streams_.clear();
        mainStream_ = 0;
        streamSecond_ = tick;
        detector_.Reset();
    }

    if ((dxgi && (id == kDxgiPresentStop || id == kDxgiPresentMpoStop)) || (d3d9 && id == kD3d9PresentStop)) {
        if (header.ProcessId != game) return;
        for (Stream& s : streams_) {
            if (s.presentStart && s.presentThread == header.ThreadId) {
                s.lastPresentTicks = tick - s.presentStart;
                s.presentStart = 0;
            }
        }
        return;
    }

    uint64_t key = 0;
    if ((dxgi && (id == kDxgiPresentStart || id == kDxgiPresentMpoStart)) || (d3d9 && id == kD3d9PresentStart)) {
        const bool is32 = (header.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0;
        key = is32 ? ReadAt<uint32_t>(event, 0) : ReadAt<uint64_t>(event, 0);
        if (dxgi && (ReadAt<uint32_t>(event, is32 ? 4 : 8) & kDxgiPresentTest)) return;
    } else if (kernel && id == kKernelPresent) {
        key = header.ThreadId;
    } else {
        return;
    }

    {
        std::lock_guard guard(lock_);
        FrameCount& count = frameCounts_[header.ProcessId];
        ++(kernel ? count.kernel : count.api);
    }
    if (game && header.ProcessId == game) OnGameFrame(tick, header.ThreadId, key, kernel);
}

void Monitor::OnGameFrame(uint64_t tick, uint32_t thread, uint64_t key, bool kernel) {
    if (static_cast<double>(tick - streamSecond_) >= 1000 * ticksPerMs_ && tick > streamSecond_) {
        ChooseStream();
        streamSecond_ = tick;
    }
    size_t index = 0;
    while (index < streams_.size() && (streams_[index].key != key || streams_[index].kernel != kernel)) ++index;
    if (index == streams_.size()) {
        if (index == 32) return;  // far more than any real game has
        streams_.push_back({key, kernel});
    }
    Stream& stream = streams_[index];
    ++stream.framesThisSecond;
    if (!kernel) {
        stream.presentThread = thread;
        stream.presentStart = tick;
    }
    if (index != mainStream_) return;

    const std::optional<Stutter> stutter = detector_.OnFrame(tick, thread, stream.lastPresentTicks);
    stream.lastPresentTicks = 0;
    frames_.fetch_add(1, std::memory_order_relaxed);
    fps_.store(static_cast<float>(detector_.Fps()), std::memory_order_relaxed);
    normalMs_.store(static_cast<float>(detector_.NormalMs()), std::memory_order_relaxed);
    if (stutter && tick > quietUntil_) OnStutter(*stutter);
}

// A game can have several swap chains, and DirectX frames also show up as kernel presents.
// Follow the busiest one and prefer DirectX, which also tells us the time spent in Present().
void Monitor::ChooseStream() {
    size_t best = mainStream_;
    const auto score = [](const Stream& s) {
        return s.framesLastSecond >= 10 ? s.framesLastSecond + (s.kernel ? 0u : 100000u) : 0u;
    };
    for (Stream& s : streams_) {
        s.framesLastSecond = s.framesThisSecond;
        s.framesThisSecond = 0;
    }
    for (size_t i = 0; i < streams_.size(); ++i) {
        if (score(streams_[i]) > score(streams_[best]) * 5 / 4) best = i;
    }
    if (best != mainStream_) {
        mainStream_ = best;
        detector_.Reset();
        Log(LogLevel::Info, "frames", "following %s frame source at about %u FPS (%zu sources seen)",
            streams_[best].kernel ? "Vulkan/OpenGL" : "DirectX", streams_[best].framesLastSecond,
            streams_.size());
    }
}

void Monitor::OnStutter(const Stutter& stutter) {
    const uint32_t game = gamePid_;
    Pending pending{stutter, 0};
    std::lock_guard guard(lock_);
    // Which program was in front when the stutter began, and did that change?
    uint32_t inFront = 0;
    for (const FocusChange& change : focus_) {
        if (change.tick <= stutter.startTick) {
            inFront = change.pid;
        } else if (change.tick <= stutter.endTick && change.pid != game) {
            pending.focusPid = change.pid;
        }
    }
    if (inFront != game && config_.targetExe.empty()) {
        ++ignoredStutters_;  // games slow down on purpose in the background
        return;
    }
    pending_.push_back(pending);
    nextPendingEnd_ = pending_.front().stutter.endTick;
}

// ---- Kernel reader thread --------------------------------------------------

void WINAPI Monitor::KernelCallback(PEVENT_RECORD event) {
    static_cast<Monitor*>(event->UserContext)->OnKernelEvent(*event);
}

void Monitor::OnKernelEvent(const EVENT_RECORD& event) {
    const EVENT_HEADER& header = event.EventHeader;
    const uint64_t tick = static_cast<uint64_t>(header.TimeStamp.QuadPart);
    const uint8_t type = header.EventDescriptor.Opcode;
    const uint16_t cpu = event.BufferContext.ProcessorIndex;

    if (IsEqualGUID(header.ProviderId, kThreadClass)) {
        if (type == 36) {  // CSwitch
            if (event.UserDataLength >= 24) {
                ring_->Push(Record::Switch(tick, cpu, ReadAt<uint32_t>(event, 0),
                                           ReadAt<uint32_t>(event, 4), ReadAt<uint8_t>(event, 14),
                                           ReadAt<uint8_t>(event, 12)));
            }
        } else if (type == 50) {  // ReadyThread
            const uint32_t thread = ReadAt<uint32_t>(event, 0);
            if (names_->ProcessOfThread(thread) == gamePid_) {
                ring_->Push({tick, 0, thread, cpu, RecordType::Ready});
            }
        } else if (type >= 1 && type <= 4) {  // start, end, and the lists at session start / end
            const uint32_t pid = ReadAt<uint32_t>(event, 0), thread = ReadAt<uint32_t>(event, 4);
            if (type != 2) {
                names_->AddThread(thread, pid);
                if (pid == gamePid_) names_->AddThreadName(thread, ReadText(event, 72));
            }
        } else if (type == 72) {  // a thread was given a name
            if (ReadAt<uint32_t>(event, 0) == gamePid_) {
                names_->AddThreadName(ReadAt<uint32_t>(event, 4), ReadText(event, 8));
            }
        }
    } else if (IsEqualGUID(header.ProviderId, kPerfInfoClass)) {
        const bool dpc = type == 66 || type == 68 || type == 69 || type == 70;
        const bool isr = type == 67 || type == 50 || type == 95;
        const uint64_t began = ReadAt<uint64_t>(event, 0);
        if ((dpc || isr) && event.UserDataLength >= 16 && began && tick > began &&
            static_cast<double>(tick - began) >= kIgnoreInterruptMs * ticksPerMs_) {
            const uint32_t duration = static_cast<uint32_t>((std::min<uint64_t>)(tick - began, UINT32_MAX));
            ring_->Push({tick, ReadAt<uint64_t>(event, 8), duration, cpu, dpc ? RecordType::Dpc : RecordType::Isr});
        }
    } else if (IsEqualGUID(header.ProviderId, kDiskClass)) {
        if ((type == 10 || type == 11) && event.UserDataLength >= 52) {
            const uint64_t duration = (std::min<uint64_t>)(ReadAt<uint64_t>(event, 40), UINT32_MAX);
            const uint64_t bytes = ReadAt<uint32_t>(event, 8);
            ring_->Push({tick, ReadAt<uint32_t>(event, 48) | bytes << 32, static_cast<uint32_t>(duration), cpu,
                         type == 10 ? RecordType::DiskRead : RecordType::DiskWrite});
        }
    } else if (IsEqualGUID(header.ProviderId, kPageFaultClass)) {
        if (type == 32 && event.UserDataLength >= 40) {
            const uint64_t began = ReadAt<uint64_t>(event, 0);
            if (began && tick > began) {
                const uint64_t bytes = ReadAt<uint32_t>(event, 36);
                ring_->Push({tick, ReadAt<uint32_t>(event, 32) | bytes << 32,
                             static_cast<uint32_t>((std::min<uint64_t>)(tick - began, UINT32_MAX)), cpu,
                             RecordType::HardFault});
            }
        }
    } else if (IsEqualGUID(header.ProviderId, kProcessClass)) {
        OnProcessEvent(event);
    }

    const uint64_t count = kernelEvents_.fetch_add(1, std::memory_order_relaxed);
    if (count % 4096 == 0) {
        const DWORD here = GetCurrentProcessorNumber();
        ++samplesTotal_;
        if (here < cpus_.isEfficiency.size() && cpus_.isEfficiency[here]) ++samplesOnEfficiency_;
        if (!listsLogged_ && tick > kernelStart_ + QpcFrequency() * 2) {
            listsLogged_ = true;
            Log(names_->ThreadCount() ? LogLevel::Info : LogLevel::Error, "trace",
                "kernel trace knows %zu threads and %zu programs, and %zu threads of the game", names_->ThreadCount(),
                names_->ProcessCount(), names_->NamedThreadCount());
        }
    }
    if (tick > nextPendingEnd_.load(std::memory_order_relaxed)) {
        const uint64_t margin = static_cast<uint64_t>(kAfterStutterMs * ticksPerMs_);
        if (tick > nextPendingEnd_ + margin) ReportPending(tick - margin);
    }
}

void Monitor::OnProcessEvent(const EVENT_RECORD& event) {
    const uint8_t type = event.EventHeader.EventDescriptor.Opcode;
    const uint8_t version = event.EventHeader.EventDescriptor.Version;
    if (type != 1 && type != 3) return;
    const uint32_t pid = ReadAt<uint32_t>(event, 8);

    // key(8) pid(4) parent(4) session(4) exit(4) directory(8) [flags(4) from v4] sid(variable) name
    size_t offset = version >= 4 ? 36 : version == 3 ? 32 : 0;
    std::string name;
    if (offset) {
        if (ReadAt<uint32_t>(event, offset) == 0) {
            offset += 4;  // no user
        } else {
            offset += 16;                                      // TOKEN_USER
            offset += 8 + 4 * ReadAt<uint8_t>(event, offset + 1);  // SID with its sub-authorities
        }
        for (; offset < event.UserDataLength; ++offset) {
            const char c = ReadAt<char>(event, offset);
            if (!c) break;
            name += c;
        }
    }
    names_->AddProcess(pid, name);
    if (type == 1) {
        ring_->Push({static_cast<uint64_t>(event.EventHeader.TimeStamp.QuadPart), ReadAt<uint32_t>(event, 12), pid, 0,
                     RecordType::ProcessStart});
    }
}

void Monitor::ReportPending(uint64_t recordedUntil) {
    for (;;) {
        Pending next;
        {
            std::lock_guard guard(lock_);
            if (pending_.empty() || pending_.front().stutter.endTick > recordedUntil) {
                nextPendingEnd_ = pending_.empty() ? UINT64_MAX : pending_.front().stutter.endTick;
                return;
            }
            next = pending_.front();
            pending_.pop_front();
        }
        Report(next);
    }
}

void Monitor::Report(const Pending& pending) {
    static const RecordRing kNoRecords(1);
    static const NameTable kNoNames;
    const Stutter& s = pending.stutter;

    MEMORYSTATUSEX memory{sizeof(memory)};
    GlobalMemoryStatusEx(&memory);
    AnalysisInput input;
    input.stutter = s;
    input.gamePid = gamePid_;
    input.cpuCount = cpus_.logicalCpus;
    input.ticksPerMs = ticksPerMs_;
    input.freeMemoryPercent = 100 - memory.dwMemoryLoad;
    input.focusPid = pending.focusPid;

    const uint64_t began = QpcNow();
    const Analysis analysis = Analyze(ring_ ? *ring_ : kNoRecords, input, names_ ? *names_ : kNoNames);
    const double analysisMs = QpcToMs(QpcNow() - began);

    const Cause& top = analysis.causes.front();
    std::string culprit = top.culprit;
    if (top.type == CauseType::Driver) culprit = DescribeDriver(culprit);
    else if (top.pid && top.pid != input.gamePid && top.pid != 4) culprit = DescribeProcess(top.pid, culprit);

    const uint32_t number = ++stutters_;
    {
        std::lock_guard guard(lock_);
        ++causeCounts_[std::string(CauseName(top.type)) + ": " + culprit];
    }

    const std::string when = LocalTimeFromQpc(s.endTick);
    Log(LogLevel::Info, "stutter", "#%u %s at %s: %.1f ms, normal %.1f ms, %.0f FPS", number,
        KindName(s.kind), when.c_str(), s.frameMs, s.normalMs, s.fps);
    std::string details;
    for (size_t i = 0; i < analysis.causes.size(); ++i) {
        const Cause& c = analysis.causes[i];
        Log(LogLevel::Info, "stutter", "   cause %zu: %s [%s] confidence %.2f, %.1f ms: %s", i + 1,
            CauseName(c.type), i ? c.culprit.c_str() : culprit.c_str(), c.confidence, c.explainedMs,
            c.text.c_str());
        if (i) details += Format("Also possible (%.0f%%): %s | ", c.confidence * 100, c.text.c_str());
    }
    for (const std::string& line : analysis.evidence) {
        Log(LogLevel::Info, "stutter", "   %s", line.c_str());
        details += line + " | ";
    }
    if (analysisMs > 50) {
        Log(LogLevel::Warn, "stutter", "   analysis took %.0f ms", analysisMs);
    }
    if (details.size() >= 3) details.resize(details.size() - 3);

    AppendLine(kStutterFile, kStutterHeader,
               Format("%s\t%s\t%s\t%.1f\t%.1f\t%.0f\t%s\t%s\t%.2f\t%s\t%s", when.c_str(), gameName_.c_str(),
                      KindName(s.kind), s.frameMs, s.normalMs, s.fps, CauseName(top.type), culprit.c_str(),
                      top.confidence, top.text.c_str(), details.c_str()));
}

// ---- Main thread -----------------------------------------------------------

void Monitor::OnForeground(HWND window) {
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (!pid) return;
    std::lock_guard guard(lock_);
    focus_.push_back({QpcNow(), pid});
    if (focus_.size() > 32) focus_.pop_front();
}

const std::string& Monitor::CachedName(uint32_t pid) {
    if (nameCache_.size() > 500) nameCache_.clear();
    auto [entry, added] = nameCache_.try_emplace(pid);
    if (added) entry->second = ExeNameOf(pid);
    return entry->second;
}

double Monitor::FramesPerSecond(uint32_t pid) const {
    FrameCount sum;
    for (const auto& counts : recentCounts_) {
        if (const auto found = counts.find(pid); found != counts.end()) {
            sum.api += found->second.api;
            sum.kernel += found->second.kernel;
        }
    }
    const double seconds = static_cast<double>((std::max<size_t>)(recentCounts_.size(), 1));
    return (std::max)(sum.api, sum.kernel) / seconds;
}

void Monitor::Tick() {
    {
        std::lock_guard guard(lock_);
        recentCounts_.push_back(std::move(frameCounts_));
        frameCounts_.clear();
    }
    if (recentCounts_.size() > 3) recentCounts_.pop_front();

    CheckTraces();
    FindGame();
    if (gamePid_) {
        ticksWithoutFrames_ = FramesPerSecond(gamePid_) > 0 ? 0 : ticksWithoutFrames_ + 1;
        if (gameProcess_ && WaitForSingleObject(gameProcess_, 0) == WAIT_OBJECT_0) {
            ReleaseGame("the game closed");
        } else if (ticksWithoutFrames_ >= kReleaseTicks) {
            ReleaseGame("no frames for 30 seconds");
        }
    }

    const uint64_t now = QpcNow();
    if (now - lastHeartbeat_ >= kHeartbeatSeconds * QpcFrequency()) {
        MeasureSelf();
        if (gamePid_) LogHeartbeat();
        lastHeartbeat_ = now;
    }
    if (!gamePid_ && now - lastPresenterLog_ >= 15 * QpcFrequency()) {
        LogPresenters();
        lastPresenterLog_ = now;
    }
}

void Monitor::FindGame() {
    if (!config_.targetExe.empty()) {
        if (gamePid_) return;
        for (const auto& [pid, frames] : recentCounts_.back()) {
            if (ToLower(CachedName(pid)) == config_.targetExe) {
                SetGame(pid, WindowOf(pid), CachedName(pid), "set in config.ini");
                return;
            }
        }
        return;
    }

    const HWND window = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (!pid || pid == gamePid_ || FramesPerSecond(pid) < kGameFps) {
        candidatePid_ = 0;
        return;
    }
    if (pid != candidatePid_) {
        candidatePid_ = pid;
        candidateTicks_ = 0;
    }
    const std::string& name = CachedName(pid);
    const bool ignored = std::find(config_.ignoredExes.begin(), config_.ignoredExes.end(),
                                   ToLower(name)) != config_.ignoredExes.end();
    if (++candidateTicks_ == 1 && ignored) {
        Log(LogLevel::Info, "game", "%s is drawing %.0f FPS but is on the ignore list", name.c_str(),
            FramesPerSecond(pid));
    }
    const bool fullscreen = CoversScreen(window);
    if (!ignored && candidateTicks_ >= (fullscreen ? kTicksFullscreen : kTicksWindowed)) {
        if (gamePid_) ReleaseGame("another game is in front");
        SetGame(pid, window, name, fullscreen ? "full screen" : "steady frames in a window");
        candidatePid_ = 0;
    }
}

void Monitor::SetGame(uint32_t pid, HWND window, const std::string& name, const char* why) {
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (process ? WaitForSingleObject(process, 0) == WAIT_OBJECT_0 : GetLastError() == ERROR_INVALID_PARAMETER) {
        if (process) CloseHandle(process);
        return;  // it has just closed; these are its last frames
    }
    gameName_ = GameLabel(window, name.empty() ? Format("process %u", pid) : name);
    memoryUsersLogged_ = false;
    gameProcess_ = process;
    gameSince_ = QpcNow();
    ticksWithoutFrames_ = 0;
    frames_ = 0;
    stutters_ = ignoredStutters_ = 0;
    {
        std::lock_guard guard(lock_);
        causeCounts_.clear();
        pending_.clear();
        nextPendingEnd_ = UINT64_MAX;
    }
    Log(LogLevel::Info, "game", "found %s (pid %u, %.0f FPS, %s)%s", gameName_.c_str(), pid,
        FramesPerSecond(pid), why, gameProcess_ ? "" : ", protected process: exit seen by missing frames");
    quietUntil_ = gameSince_ + static_cast<uint64_t>(kSettleMs * ticksPerMs_);
    gamePid_ = pid;
    traceRestarts_ = 0;
    MeasureSelf();
    selfCpuPeak_ = 0;
    lastHeartbeat_ = gameSince_;
    kernelEventsAtHeartbeat_ = kernelEvents_;
    StartKernelTrace();
}

void Monitor::ReleaseGame(const char* why) {
    MeasureSelf();
    LogHeartbeat();
    StopKernelTrace();
    const double seconds = QpcToMs(QpcNow() - gameSince_) / 1000;
    Log(LogLevel::Info, "game", "finished %s: %s. %.0f s, %llu frames, %u stutters, %u ignored in the background",
        gameName_.c_str(), why, seconds, static_cast<unsigned long long>(frames_), stutters_.load(),
        ignoredStutters_.load());
    {
        std::lock_guard guard(lock_);
        std::vector<std::pair<uint32_t, std::string>> sorted;
        for (const auto& [cause, count] : causeCounts_) sorted.emplace_back(count, cause);
        std::sort(sorted.rbegin(), sorted.rend());
        for (const auto& [count, cause] : sorted) {
            Log(LogLevel::Info, "game", "   %u x %s", count, cause.c_str());
        }
    }
    gamePid_ = 0;
    fps_ = normalMs_ = 0;
    gameName_.clear();
    if (gameProcess_) CloseHandle(gameProcess_);
    gameProcess_ = nullptr;
}

void Monitor::StartKernelTrace() {
    ring_ = std::make_unique<RecordRing>(kRingRecords);
    names_ = std::make_unique<NameTable>();
    listsLogged_ = false;
    const size_t drivers = names_->LoadDrivers();
    Log(drivers ? LogLevel::Info : LogLevel::Warn, "names", "%zu drivers listed%s", drivers,
        drivers ? "" : ": driver names will be missing");

    TraceSession::Options options{kKernelSessionName};
    options.kernelFlags = kKernelFlags;
    options.bufferKb = 64;
    options.minBuffers = static_cast<ULONG>(cpus_.logicalCpus) * 2 + 8;
    options.maxBuffers = options.minBuffers * 3;
    kernelStart_ = QpcNow();
    if (kernelTrace_.Start(options) == ERROR_SUCCESS &&
        kernelTrace_.Read(KernelCallback, this) == ERROR_SUCCESS) {
        error_.clear();
        return;
    }
    error_ = "Causes cannot be shown, see monitor.log.";
    StopKernelTrace();
}

void Monitor::StopKernelTrace() {
    kernelTrace_.Stop();  // the reader delivers what is left before it ends
    ReportPending(UINT64_MAX - 1);
    ring_.reset();
    names_.reset();
}

void Monitor::CheckTraces() {
    if (frameTrace_.EndedUnexpectedly()) {
        frameTrace_.Stop();
        if (++traceRestarts_ <= kMaxTraceRestarts) {
            Log(LogLevel::Warn, "trace", "frame trace was stopped by another program, restarting");
            Start();
        } else {
            error_ = "Another program keeps stopping the frame trace";
            Log(LogLevel::Error, "trace", "%s", error_.c_str());
        }
    }
    if (!gamePid_) return;
    if (kernelTrace_.EndedUnexpectedly() && traceRestarts_ < kMaxTraceRestarts) {
        ++traceRestarts_;
        Log(LogLevel::Warn, "trace", "kernel trace was stopped by another program, restarting");
        StopKernelTrace();
        StartKernelTrace();
    } else if (!kernelTrace_.Running()) {
        ReportPending(UINT64_MAX - 1);  // still report them, without a cause
    }
}

// ---- Self-check ------------------------------------------------------------

void Monitor::MeasureSelf() {
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return;
    const auto value = [](const FILETIME& t) { return static_cast<uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
    const uint64_t used = value(kernel) + value(user);  // 100 ns units
    const uint64_t now = QpcNow();
    const double elapsedMs = QpcToMs(now - selfCpuAt_);
    if (selfCpuAt_ && elapsedMs > 0) {
        selfCpuPercent_ = static_cast<double>(used - selfCpuTime_) / 10000 / elapsedMs /
                          (std::max)(cpus_.logicalCpus, 1) * 100;
        selfCpuPeak_ = (std::max)(selfCpuPeak_, selfCpuPercent_);
    }
    selfCpuTime_ = used;
    selfCpuAt_ = now;
    PROCESS_MEMORY_COUNTERS memory{sizeof(memory)};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory))) {
        selfMemoryMb_ = static_cast<double>(memory.WorkingSetSize) / 1048576;
    }
}

void Monitor::LogHeartbeat() {
    const uint64_t events = kernelEvents_;
    const double seconds = QpcToMs(QpcNow() - lastHeartbeat_) / 1000;
    const TraceSession::Stats kernel = kernelTrace_.Query();
    const TraceSession::Stats frames = frameTrace_.Query();
    const uint64_t samples = samplesTotal_;
    MEMORYSTATUSEX memory{sizeof(memory)};
    GlobalMemoryStatusEx(&memory);
    if (memory.dwMemoryLoad > 85 && !memoryUsersLogged_) {
        LogMemoryUsers();
        memoryUsersLogged_ = true;
    }
    Log(LogLevel::Info, "health",
        "%s %.0f FPS, normal frame %.1f ms, %u stutters, %u ignored, RAM %lu%% free | kernel events %.0f/s, lost %lu "
        "(frames lost %lu), buffers %lu x %lu KB | self: CPU %.2f%% (peak %.2f%%), RAM %.0f MB, on E-cores %.0f%%",
        gameName_.c_str(), fps_.load(), normalMs_.load(), stutters_.load(), ignoredStutters_.load(),
        100 - memory.dwMemoryLoad, static_cast<double>(events - kernelEventsAtHeartbeat_) / seconds, kernel.eventsLost, frames.eventsLost,
        kernel.buffers, kernel.bufferKb, selfCpuPercent_, selfCpuPeak_, selfMemoryMb_,
        samples ? 100.0 * static_cast<double>(samplesOnEfficiency_) / static_cast<double>(samples) : 0.0);
    kernelEventsAtHeartbeat_ = events;
    if (kernel.eventsLost || kernel.realTimeBuffersLost) {
        Log(LogLevel::Warn, "health", "Windows dropped %lu events and %lu buffers: some causes may be incomplete",
            kernel.eventsLost, kernel.realTimeBuffersLost);
    }
}

// Once per game, when RAM is nearly full: who has it?
void Monitor::LogMemoryUsers() {
    std::vector<DWORD> pids(4096);
    DWORD bytes = 0;
    if (!EnumProcesses(pids.data(), static_cast<DWORD>(pids.size() * sizeof(DWORD)), &bytes)) return;
    std::map<std::string, std::pair<double, int>> programs;  // name -> MB, processes
    for (size_t i = 0; i < bytes / sizeof(DWORD); ++i) {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pids[i]);
        if (!process) continue;
        PROCESS_MEMORY_COUNTERS memory{sizeof(memory)};
        if (GetProcessMemoryInfo(process, &memory, sizeof(memory))) {
            auto& [megabytes, count] = programs[ExeNameOf(pids[i])];
            megabytes += static_cast<double>(memory.WorkingSetSize) / 1048576;
            ++count;
        }
        CloseHandle(process);
    }
    std::vector<std::pair<double, std::string>> sorted;
    for (const auto& [name, use] : programs) {
        sorted.emplace_back(use.first, use.second > 1 ? Format("%s x%d", name.c_str(), use.second) : name);
    }
    std::sort(sorted.rbegin(), sorted.rend());
    std::string text;
    for (size_t i = 0; i < sorted.size() && i < 8; ++i) {
        text += Format("%s%s %.0f MB", i ? ", " : "", sorted[i].second.c_str(), sorted[i].first);
    }
    Log(LogLevel::Warn, "health", "RAM is almost full. Largest programs: %s", text.c_str());
}

// Helps to see why a game was not picked up. Logged only when the list changes.
void Monitor::LogPresenters() {
    std::map<std::string, double> programs;
    for (const auto& [pid, frames] : recentCounts_.back()) {
        const std::string& name = CachedName(pid);
        programs[name.empty() ? Format("process %u", pid) : name] += FramesPerSecond(pid);
    }
    std::string names, text;
    for (const auto& [name, fps] : programs) {
        names += name + ";";
        text += Format("%s%s %.0f", text.empty() ? "" : ", ", name.c_str(), fps);
    }
    if (names == lastPresenters_) return;
    lastPresenters_ = names;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    Log(LogLevel::Info, "game", "no game yet. Drawing frames per second: %s. In front: %s",
        text.empty() ? "none" : text.c_str(), CachedName(pid).c_str());
}

void Monitor::FillStatus(SharedStatus& status) {
    status.size = sizeof(SharedStatus);
    status.monitorPid = GetCurrentProcessId();
    status.state = !error_.empty() ? MonitorState::Error
                   : gamePid_     ? MonitorState::Monitoring
                                  : MonitorState::WaitingForGame;
    status.stutterCount = stutters_;
    status.fps = fps_;
    status.normalFrameMs = normalMs_;
    status.selfCpuPercent = static_cast<float>(selfCpuPercent_);
    status.selfMemoryMb = static_cast<float>(selfMemoryMb_);
    wcsncpy_s(status.game, Wide(gameName_).c_str(), _TRUNCATE);
    wcsncpy_s(status.message, Wide(error_).c_str(), _TRUNCATE);
}

}  // namespace gm
