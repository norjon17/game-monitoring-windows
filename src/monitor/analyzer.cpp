#include "analyzer.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <unordered_map>

#include "../common/common.h"

namespace gm {

namespace {

// Values from Windows' KTHREAD_STATE and KWAIT_REASON.
constexpr uint8_t kStateReady = 1, kStateStandby = 3, kStateDeferredReady = 7;
constexpr uint8_t kReasonQuantumEnd = 30, kReasonDispatchInt = 31, kReasonPreempted = 32;

constexpr uint32_t kUnknownPid = 0;
constexpr uint32_t kSystemPid = 4;
constexpr size_t kExtraGameThreads = 3;
constexpr double kLeadMs = 500;  // looked at before the stutter, to know what is normal

// What counts as unusual for the game itself
constexpr double kBusyThread = 0.8;          // share of the stutter one thread was running
constexpr double kFloodedCpu = 0.6;          // share of all CPU threads used by the game
constexpr double kLoadingMbPerSecond = 60;
constexpr double kLoadingMinMb = 5;

// The thread wanted to keep running but lost its core.
bool WasPushedOff(const Record& r) {
    const uint8_t state = r.OldState();
    const uint8_t reason = r.OldReason();
    return (state == kStateReady || state == kStateStandby || state == kStateDeferredReady) &&
           (reason == kReasonQuantumEnd || reason == kReasonDispatchInt || reason == kReasonPreempted);
}

double Clamp01(double value) { return std::clamp(value, 0.0, 1.0); }

template <typename Key>
std::vector<std::pair<Key, double>> TopEntries(const std::unordered_map<Key, double>& values,
                                               size_t count) {
    std::vector<std::pair<Key, double>> sorted(values.begin(), values.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& l, const auto& r) { return l.second > r.second; });
    if (sorted.size() > count) sorted.resize(count);
    return sorted;
}

struct Core {
    bool known = false;
    uint32_t thread = 0;
    uint64_t since = 0;
};

struct Run {
    uint64_t from, to;
    uint32_t thread;
};

// A game thread that could run but has no core.
struct Waiting {
    uint64_t since;
    int cpu;  // core it was pushed off, or kAnyCpu when it had just woken up
};
constexpr int kAnyCpu = -1;

}  // namespace

const char* CauseName(CauseType type) {
    switch (type) {
        case CauseType::FocusChange: return "FocusChange";
        case CauseType::OtherProgramCpu: return "OtherProgramCpu";
        case CauseType::Driver: return "Driver";
        case CauseType::OtherProgramDisk: return "OtherProgramDisk";
        case CauseType::GameDisk: return "GameDisk";
        case CauseType::GameLoading: return "GameLoading";
        case CauseType::LowMemory: return "LowMemory";
        case CauseType::CpuFull: return "CpuFull";
        case CauseType::GpuWait: return "GpuWait";
        case CauseType::GameCpu: return "GameCpu";
        case CauseType::Unknown: return "Unknown";
    }
    return "?";
}

Analysis Analyze(const RecordRing& ring, const AnalysisInput& in, const NameSource& names) {
    Analysis out;
    const uint64_t start = in.stutter.startTick;
    const uint64_t end = in.stutter.endTick;
    const uint64_t leadTicks = static_cast<uint64_t>(kLeadMs * in.ticksPerMs);
    const uint64_t leadStart = start > leadTicks ? start - leadTicks : 0;
    const double windowMs = static_cast<double>(end - start) / in.ticksPerMs;
    const double excessMs = (std::max)(in.stutter.excessMs, 1.0);

    // Milliseconds of [from, to) that fall inside [low, end).
    const auto overlapMs = [&](uint64_t from, uint64_t to, uint64_t low) {
        from = (std::max)(from, low);
        to = (std::min)(to, end);
        return to > from ? static_cast<double>(to - from) / in.ticksPerMs : 0.0;
    };

    std::unordered_map<uint32_t, double> threadMs;      // CPU time per thread in the window
    std::unordered_map<uint32_t, double> gameThreadMs;  // same for game threads, including lead time
    std::unordered_map<uint32_t, std::unordered_map<uint32_t, double>> heldUpMs;  // victim -> pid -> ms
    std::unordered_map<uint32_t, double> faultMs;       // game thread -> ms waiting for memory pages
    std::unordered_map<uint32_t, double> diskBytes;     // pid -> bytes, including lead time
    std::unordered_map<uint32_t, double> gameDiskMs;    // game thread -> ms of its own disk requests
    std::map<std::string, std::map<uint16_t, double>> driverMs;  // driver -> cpu -> ms
    std::map<std::string, double> driverLongestMs;
    std::unordered_map<uint64_t, std::string> driverNames;
    std::vector<std::pair<uint32_t, uint32_t>> started;  // pid, parent pid
    double readBytes = 0, writtenBytes = 0;             // all programs, during the stutter only
    double loadedBytes = 0;                             // read by the game or by Windows for it
    double slowestDiskMs = 0;
    size_t switches = 0;

    std::vector<Core> cores(static_cast<size_t>((std::max)(in.cpuCount, 1)));
    std::vector<std::vector<Run>> runs(cores.size());    // who ran on each core during the window
    std::unordered_map<uint32_t, Waiting> waiting;       // by game thread
    std::unordered_map<uint32_t, uint16_t> lastCpu;      // by game thread

    const auto processOf = [&](uint32_t thread) {
        return thread == 0 ? kUnknownPid : names.ProcessOfThread(thread);
    };
    const auto addCoreTime = [&](size_t cpu, uint64_t until) {
        const Core& core = cores[cpu];
        if (!core.known || core.thread == 0) return;
        const double inWindow = overlapMs(core.since, until, start);
        if (inWindow > 0) {
            threadMs[core.thread] += inWindow;
            runs[cpu].push_back({core.since, until, core.thread});
        }
        const double withLead = overlapMs(core.since, until, leadStart);
        if (withLead > 0 && processOf(core.thread) == in.gamePid) gameThreadMs[core.thread] += withLead;
    };
    // Blames whoever ran on `cpu` while a game thread was waiting for a core.
    const auto blame = [&](uint32_t victim, size_t cpu, uint64_t since, uint64_t until) {
        const auto charge = [&](uint32_t thread, uint64_t from, uint64_t to) {
            const double ms = overlapMs((std::max)(from, since), (std::min)(to, until), start);
            if (ms > 0 && thread != victim) heldUpMs[victim][processOf(thread)] += ms;
        };
        if (cpu >= cores.size()) return;
        for (auto run = runs[cpu].rbegin(); run != runs[cpu].rend() && run->to > since; ++run) {
            charge(run->thread, run->from, run->to);
        }
        const Core& core = cores[cpu];
        if (core.known && core.thread != 0) charge(core.thread, core.since, until);
    };

    const uint64_t oldest = ring.Size() ? ring[0].tick : end;
    const uint64_t newest = ring.Size() ? ring[ring.Size() - 1].tick : start;
    if (newest > start && oldest < end && end > start) {
        out.coverage = overlapMs(oldest, newest, start) / windowMs;
    }

    // Records are in time order: skip everything before the lead time.
    size_t first = 0;
    for (size_t count = ring.Size(); count > 0;) {
        const size_t half = count / 2;
        if (ring[first + half].tick < leadStart) {
            first += half + 1;
            count -= half + 1;
        } else {
            count = half;
        }
    }
    for (size_t i = first; i < ring.Size(); ++i) {
        const Record& r = ring[i];
        // Disk, DPC, ISR and fault records are written when the work ends, so late ones still count.
        if (r.type == RecordType::Switch) {
            if (r.tick >= end) continue;
            if (r.cpu >= cores.size()) {
                cores.resize(r.cpu + 1);
                runs.resize(r.cpu + 1);
            }
            if (r.tick >= start) ++switches;
            addCoreTime(r.cpu, r.tick);
            cores[r.cpu].known = false;  // its time is now in `runs`

            if (const auto w = waiting.find(r.a); w != waiting.end()) {
                blame(r.a, w->second.cpu == kAnyCpu ? r.cpu : w->second.cpu, w->second.since, r.tick);
                waiting.erase(w);
            }
            if (processOf(r.OldThread()) == in.gamePid) {
                lastCpu[r.OldThread()] = r.cpu;
                if (WasPushedOff(r)) waiting[r.OldThread()] = {r.tick, r.cpu};
            }
            cores[r.cpu] = {true, r.a, r.tick};
            continue;
        }

        if (r.type == RecordType::Ready) {  // only recorded for game threads
            if (r.tick < end) waiting.try_emplace(r.a, Waiting{r.tick, kAnyCpu});
            continue;
        }

        if (r.type == RecordType::ProcessStart) {
            if (r.tick >= leadStart && r.tick < end) started.emplace_back(r.a, r.Thread());
            continue;
        }

        const uint64_t began = r.tick - r.a;
        const double inWindow = overlapMs(began, r.tick, start);
        switch (r.type) {
            case RecordType::Dpc:
            case RecordType::Isr:
                if (inWindow > 0) {
                    auto [name, added] = driverNames.try_emplace(r.b);
                    if (added) name->second = names.DriverAt(r.b);
                    driverMs[name->second][r.cpu] += inWindow;
                    double& longest = driverLongestMs[name->second];
                    longest = (std::max)(longest, inWindow);
                }
                break;
            case RecordType::DiskRead:
            case RecordType::DiskWrite: {
                if (overlapMs(began, r.tick, leadStart) <= 0) break;
                const uint32_t pid = processOf(r.Thread());
                diskBytes[pid] += r.Bytes();
                if (inWindow > 0) {
                    const bool read = r.type == RecordType::DiskRead;
                    (read ? readBytes : writtenBytes) += r.Bytes();
                    // Windows' file cache reads ahead on behalf of programs, as "System".
                    if (read && (pid == in.gamePid || pid == kSystemPid)) loadedBytes += r.Bytes();
                    slowestDiskMs = (std::max)(slowestDiskMs, static_cast<double>(r.a) / in.ticksPerMs);
                    if (pid == in.gamePid) gameDiskMs[r.Thread()] += inWindow;
                }
                break;
            }
            case RecordType::HardFault:
                if (inWindow > 0 && processOf(r.Thread()) == in.gamePid) faultMs[r.Thread()] += inWindow;
                break;
            default:
                break;
        }
    }
    for (const auto& [thread, w] : waiting) {
        const auto last = lastCpu.find(thread);
        if (w.cpu != kAnyCpu) blame(thread, w.cpu, w.since, end);
        else if (last != lastCpu.end()) blame(thread, last->second, w.since, end);
    }
    for (size_t cpu = 0; cpu < cores.size(); ++cpu) addCoreTime(cpu, end);

    // The threads whose delays matter: the one drawing frames plus the game's busiest ones.
    std::vector<uint32_t> keyThreads{in.stutter.threadId};
    for (const auto& [thread, ms] : TopEntries(gameThreadMs, kExtraGameThreads + 1)) {
        if (keyThreads.size() <= kExtraGameThreads && thread != in.stutter.threadId) {
            keyThreads.push_back(thread);
        }
    }

    std::unordered_map<uint32_t, double> processMs;
    double busyMs = 0;
    for (const auto& [thread, ms] : threadMs) {
        processMs[processOf(thread)] += ms;
        busyMs += ms;
    }
    const double capacityMs = windowMs * in.cpuCount;
    const double cpuUse = Clamp01(busyMs / capacityMs);
    const double gameCores = processMs[in.gamePid] / windowMs;
    // The same just before the stutter, to tell unusual from normal for this game.
    const double leadMs = oldest < start ? (std::min)(kLeadMs, static_cast<double>(start - oldest) / in.ticksPerMs) : 0;
    const auto useBefore = [&](uint32_t thread) {
        const auto total = gameThreadMs.find(thread);
        if (total == gameThreadMs.end() || leadMs < 1) return 0.0;
        return Clamp01((total->second - threadMs[thread]) / leadMs);
    };
    double gameCoresBefore = 0;
    for (const auto& [thread, ms] : gameThreadMs) gameCoresBefore += useBefore(thread);
    std::unordered_map<uint32_t, double> gameThreadUse;  // share of the stutter
    for (const auto& [thread, ms] : gameThreadMs) gameThreadUse[thread] = Clamp01(threadMs[thread] / windowMs);
    const auto busiestThreads = TopEntries(gameThreadUse, 5);
    const auto threadLabel = [&](uint32_t thread) {
        const std::string name = names.ThreadName(thread);
        return name.empty() ? Format("thread %u", thread) : name;
    };

    const auto label = [&](uint32_t pid) -> std::string {
        if (pid == in.gamePid) return "game";
        if (pid == kUnknownPid) return "unknown program";
        if (pid == kSystemPid) return "System";
        return names.ProcessName(pid);
    };
    const auto add = [&](CauseType type, std::string culprit, uint32_t pid, double ms,
                         double confidence, std::string text) {
        out.causes.push_back({type, std::move(culprit), pid, ms, Clamp01(confidence), std::move(text)});
    };
    const auto justStarted = [&](uint32_t pid) {
        return std::any_of(started.begin(), started.end(), [&](const auto& s) { return s.first == pid; });
    };

    // --- Focus change ---
    if (in.focusPid) {
        add(CauseType::FocusChange, label(in.focusPid), in.focusPid, excessMs, 0.9,
            label(in.focusPid) + " came to the front while the game was running");
    }

    // --- Another program took the core the game was using ---
    std::unordered_map<uint32_t, double> stolenMs;
    for (uint32_t thread : keyThreads) {
        const auto found = heldUpMs.find(thread);
        if (found == heldUpMs.end()) continue;
        for (const auto& [pid, ms] : found->second) stolenMs[pid] = (std::max)(stolenMs[pid], ms);
    }
    for (const auto& [pid, ms] : TopEntries(stolenMs, 3)) {
        if (ms < 1 || pid == in.gamePid || pid == kUnknownPid) continue;
        const bool isNew = justStarted(pid);
        add(CauseType::OtherProgramCpu, label(pid), pid, ms, 0.95 * ms / excessMs + (isNew ? 0.1 : 0),
            Format("%s%s kept the game off the CPU for %.1f ms", label(pid).c_str(),
                   isNew ? " had just started and" : "", ms));
    }

    // --- Drivers ---
    std::unordered_map<std::string, double> driverWorst;
    for (const auto& [driver, perCpu] : driverMs) {
        for (const auto& [cpu, ms] : perCpu) driverWorst[driver] = (std::max)(driverWorst[driver], ms);
    }
    for (const auto& [driver, ms] : TopEntries(driverWorst, 2)) {
        // Many short interrupts are normal; one long one, or a core lost to them, is not.
        const double share = ms / excessMs;
        const bool longBlock = driverLongestMs[driver] >= 0.5;
        if (ms < 1 || (!longBlock && share < 0.3)) continue;
        const double weight = longBlock ? 0.9 : 0.5;
        add(CauseType::Driver, driver, 0, ms, weight * share,
            Format("Driver %s blocked a CPU core for %.1f ms (longest single block %.2f ms)",
                   driver.c_str(), ms, driverLongestMs[driver]));
    }

    // --- Disk and memory ---
    double worstFaultMs = 0, worstGameDiskMs = 0;
    for (uint32_t thread : keyThreads) {
        if (const auto f = faultMs.find(thread); f != faultMs.end())
            worstFaultMs = (std::max)(worstFaultMs, f->second);
        if (const auto d = gameDiskMs.find(thread); d != gameDiskMs.end())
            worstGameDiskMs = (std::max)(worstGameDiskMs, d->second);
    }
    worstFaultMs = (std::min)(worstFaultMs, windowMs);
    worstGameDiskMs = (std::min)(worstGameDiskMs, windowMs);
    // A page fault is proof that the thread was stuck; an ordinary request may run in the background.
    const double diskConfidence =
        (std::max)(0.85 * worstFaultMs, 0.6 * worstGameDiskMs) / excessMs;
    const double diskWaitMs = (std::max)(worstFaultMs, worstGameDiskMs);
    if (diskWaitMs >= 1) {
        double totalBytes = 0;
        uint32_t busiestPid = 0;
        double busiestBytes = 0;
        for (const auto& [pid, bytes] : diskBytes) {
            totalBytes += bytes;
            if (pid != in.gamePid && pid != kUnknownPid && pid != kSystemPid && bytes > busiestBytes) {
                busiestPid = pid;
                busiestBytes = bytes;
            }
        }
        if (worstFaultMs >= 1 && in.freeMemoryPercent < 8) {
            add(CauseType::LowMemory, "low memory", 0, diskWaitMs, diskConfidence + 0.05,
                Format("RAM was almost full (%u%% free) and the game waited %.1f ms for the disk",
                       in.freeMemoryPercent, diskWaitMs));
        } else if (busiestBytes > totalBytes * 0.5 && busiestBytes > 4 * 1024 * 1024) {
            add(CauseType::OtherProgramDisk, label(busiestPid), busiestPid, diskWaitMs, diskConfidence,
                Format("%s was using the disk (%.0f MB) while the game waited %.1f ms for it",
                       label(busiestPid).c_str(), busiestBytes / 1048576, diskWaitMs));
        } else {
            add(CauseType::GameDisk, "game (waiting for the disk)", in.gamePid, diskWaitMs, diskConfidence,
                Format("The game waited %.1f ms for its own files to load from disk", diskWaitMs));
        }
    }

    // --- Whole CPU busy ---
    if (cpuUse >= 0.85 && out.coverage > 0.5) {
        uint32_t busiest = 0;
        double busiestMs = 0;
        for (const auto& [pid, ms] : processMs) {
            if (pid != in.gamePid && pid != kUnknownPid && ms > busiestMs) {
                busiest = pid;
                busiestMs = ms;
            }
        }
        const double share = busiestMs / capacityMs;
        if (share >= 0.15) {
            add(CauseType::CpuFull, label(busiest), busiest, share * windowMs, 0.35 + 0.4 * share,
                Format("The CPU was %.0f%% busy and %s used %.0f%% of it", cpuUse * 100,
                       label(busiest).c_str(), share * 100));
        }
    }

    // --- GPU and the game itself ---
    if (in.stutter.presentCallMs >= 1) {
        const double ms = (std::min)(in.stutter.presentCallMs, excessMs);
        add(CauseType::GpuWait, "GPU", 0, ms, 0.7 * ms / excessMs,
            Format("The GPU could not keep up: the game waited %.1f ms to hand over a frame",
                   in.stutter.presentCallMs));
    }
    if (out.coverage > 0.5) {
        const size_t before = out.causes.size();
        const double loadedMb = loadedBytes / 1048576;
        const double loadRate = loadedMb / windowMs * 1000;
        if (loadedMb >= kLoadingMinMb && loadRate >= kLoadingMbPerSecond) {
            add(CauseType::GameLoading, "game (loading data)", in.gamePid, 0,
                0.45 + 0.25 * Clamp01(loadRate / 500),
                Format("The game was loading: %.0f MB came from the disk during this moment", loadedMb));
        }
        if (gameCores >= kFloodedCpu * in.cpuCount) {
            add(CauseType::GameCpu, "game (using the whole CPU)", in.gamePid, 0, 0.7,
                Format("The game used %.0f of %d CPU threads at once, normally %.0f. "
                       "Typical for shader compiling", gameCores, in.cpuCount, gameCoresBefore));
        }
        // The first thread that is much busier than before. One that is always busy proves nothing.
        for (const auto& [thread, use] : busiestThreads) {
            if (use < kBusyThread || useBefore(thread) >= kBusyThread) continue;
            // "Worker #3" and "Worker #7" do the same job: leave the number out of the name.
            std::string job = names.ThreadName(thread);
            while (!job.empty() && strchr("0123456789 #-_:", job.back())) job.pop_back();
            add(CauseType::GameCpu, "game (" + (job.empty() ? "one thread" : job) + " busy)", in.gamePid, use * windowMs, 0.65 * use,
                Format("The game's own %s worked for %.0f%% of this moment, before it was %.0f%%",
                       threadLabel(thread).c_str(), use * 100, useBefore(thread) * 100));
            break;
        }
        if (out.causes.size() == before) {
            add(CauseType::Unknown, "unknown", 0, 0, 0.2,
                "No other program was in the way. The game was waiting for the GPU or for itself");
        }
    } else {
        add(CauseType::Unknown, "unknown", 0, 0, 0.1, "Not enough system data was recorded to tell");
    }

    std::erase_if(out.causes, [](const Cause& c) { return c.confidence < 0.1; });
    if (out.causes.empty()) add(CauseType::Unknown, "unknown", 0, 0, 0.1, "Nothing clear was found");
    std::stable_sort(out.causes.begin(), out.causes.end(),
                     [](const Cause& l, const Cause& r) { return l.confidence > r.confidence; });

    // --- Evidence ---
    if (out.coverage == 0) {
        out.evidence.push_back(Format("No kernel events were recorded for this moment. %.1f ms inside Present, RAM %u%% free",
                                      in.stutter.presentCallMs, in.freeMemoryPercent));
        return out;
    }
    const auto listProcesses = [&](const std::unordered_map<uint32_t, double>& values, double scale,
                                   const char* unit, double minimum) {
        std::string text;
        for (const auto& [pid, value] : TopEntries(values, 6)) {
            if (value * scale < minimum) continue;
            text += Format("%s%s %.1f%s", text.empty() ? "" : ", ", label(pid).c_str(), value * scale, unit);
        }
        return text.empty() ? std::string("none") : text;
    };
    out.evidence.push_back(Format(
        "Recorded %.0f%% of the window, %zu thread switches, CPU %.0f%% busy, RAM %u%% free, %.1f ms inside Present",
        out.coverage * 100, switches, cpuUse * 100, in.freeMemoryPercent, in.stutter.presentCallMs));
    std::string busiest;
    for (const auto& [thread, use] : busiestThreads) {
        busiest += Format("%s%s %.0f%% (before: %.0f%%)", busiest.empty() ? "" : ", ", threadLabel(thread).c_str(),
                          use * 100, useBefore(thread) * 100);
    }
    out.evidence.push_back(Format("Game used %.1f CPU threads (before: %.1f). Busiest: ", gameCores, gameCoresBefore) +
                           (busiest.empty() ? "none" : busiest));
    out.evidence.push_back("CPU time: " + listProcesses(processMs, 1, " ms", 0.1));
    out.evidence.push_back("Kept game threads waiting: " + listProcesses(stolenMs, 1, " ms", 0.05));
    out.evidence.push_back(Format("Disk: read %.0f MB, wrote %.0f MB, slowest %.1f ms. With the half second before: ",
                                  readBytes / 1048576, writtenBytes / 1048576, slowestDiskMs) +
                           listProcesses(diskBytes, 1.0 / 1048576, " MB", 0.1));
    std::string drivers;
    for (const auto& [driver, ms] : TopEntries(driverWorst, 5)) {
        drivers += Format("%s%s %.2f ms (longest %.2f)", drivers.empty() ? "" : ", ", driver.c_str(), ms,
                          driverLongestMs[driver]);
    }
    out.evidence.push_back("Drivers, worst core: " + (drivers.empty() ? "none" : drivers));
    if (!started.empty()) {
        std::string list;
        for (const auto& [pid, parent] : started) {
            list += (list.empty() ? "" : ", ") + label(pid) + " (started by " + label(parent) + ")";
        }
        out.evidence.push_back("Programs that just started: " + list);
    }
    return out;
}

}  // namespace gm
