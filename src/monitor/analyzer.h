// Works out what held the game up during a stutter, from recorded kernel events. No Windows calls.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "detector.h"

namespace gm {

enum class RecordType : uint8_t { Switch, Ready, Dpc, Isr, DiskRead, DiskWrite, HardFault, ProcessStart };

// One kernel event. Kept small: hundreds of thousands are held in memory.
struct Record {
    uint64_t tick;
    uint64_t b;      // Switch: old thread | state << 32 | reason << 40. Dpc/Isr: routine address.
                     // DiskRead/DiskWrite/HardFault: thread | bytes << 32. ProcessStart: parent pid
    uint32_t a;      // Switch: new thread. Ready: thread. ProcessStart: pid. Others: duration in ticks
    uint16_t cpu;
    RecordType type;

    static Record Switch(uint64_t tick, uint16_t cpu, uint32_t newThread, uint32_t oldThread,
                         uint8_t oldState, uint8_t oldReason) {
        return {tick, oldThread | uint64_t{oldState} << 32 | uint64_t{oldReason} << 40, newThread,
                cpu, RecordType::Switch};
    }
    uint32_t OldThread() const { return static_cast<uint32_t>(b); }
    uint8_t OldState() const { return static_cast<uint8_t>(b >> 32); }
    uint8_t OldReason() const { return static_cast<uint8_t>(b >> 40); }
    uint32_t Thread() const { return static_cast<uint32_t>(b); }
    uint32_t Bytes() const { return static_cast<uint32_t>(b >> 32); }
};
static_assert(sizeof(Record) == 24);

// Fixed-size history. The newest record overwrites the oldest.
class RecordRing {
public:
    explicit RecordRing(size_t capacity) : data_(new Record[capacity]), capacity_(capacity) {}
    void Push(const Record& record) {
        data_[next_] = record;
        next_ = next_ + 1 == capacity_ ? 0 : next_ + 1;
        if (size_ < capacity_) ++size_;
    }
    size_t Size() const { return size_; }
    const Record& operator[](size_t i) const {  // 0 = oldest
        size_t index = (size_ < capacity_ ? 0 : next_) + i;
        return data_[index >= capacity_ ? index - capacity_ : index];
    }

private:
    std::unique_ptr<Record[]> data_;  // left uninitialised so unused pages cost no RAM
    size_t capacity_;
    size_t next_ = 0;
    size_t size_ = 0;
};

// Turns ids from the trace into names.
class NameSource {
public:
    virtual ~NameSource() = default;
    virtual uint32_t ProcessOfThread(uint32_t threadId) const = 0;  // 0 = unknown
    virtual std::string ThreadName(uint32_t threadId) const = 0;    // "" = has no name
    virtual std::string ProcessName(uint32_t pid) const = 0;
    virtual std::string DriverAt(uint64_t address) const = 0;
};

enum class CauseType {
    FocusChange, OtherProgramCpu, Driver, OtherProgramDisk, GameDisk, GameLoading, LowMemory,
    CpuFull, GpuWait, GameCpu, Unknown
};
const char* CauseName(CauseType type);

struct Cause {
    CauseType type = CauseType::Unknown;
    std::string culprit;       // program or driver name, or "game (what it was doing)"
    uint32_t pid = 0;          // 0 when the culprit is not a program
    double explainedMs = 0;    // how much of the lost time this accounts for
    double confidence = 0;     // 0..1
    std::string text;          // one plain sentence
};

struct AnalysisInput {
    Stutter stutter;
    uint32_t gamePid = 0;
    int cpuCount = 1;
    double ticksPerMs = 1;
    uint32_t freeMemoryPercent = 100;
    uint32_t focusPid = 0;  // program that came to the front during the stutter, 0 = none
};

struct Analysis {
    std::vector<Cause> causes;          // best first, never empty
    std::vector<std::string> evidence;  // facts for the log and the details pane
    double coverage = 0;                // share of the stutter for which kernel events were available
};

Analysis Analyze(const RecordRing& ring, const AnalysisInput& input, const NameSource& names);

}  // namespace gm
