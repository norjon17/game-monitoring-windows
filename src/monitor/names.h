// Names for the thread, process and driver ids seen in the trace. Used from one thread at a time.
#pragma once
#include <string>
#include <unordered_map>
#include <vector>

#include "analyzer.h"

namespace gm {

class NameTable : public NameSource {
public:
    void AddThread(uint32_t threadId, uint32_t pid) { threads_[threadId] = pid; }
    void AddThreadName(uint32_t threadId, std::string name) { threadNames_[threadId] = std::move(name); }
    size_t NamedThreadCount() const { return threadNames_.size(); }
    void AddProcess(uint32_t pid, std::string name) { processes_[pid] = std::move(name); }
    size_t ThreadCount() const { return threads_.size(); }
    size_t ProcessCount() const { return processes_.size(); }

    // Reads the list of loaded drivers. Returns how many have a usable address.
    size_t LoadDrivers();

    uint32_t ProcessOfThread(uint32_t threadId) const override {
        const auto found = threads_.find(threadId);
        return found == threads_.end() ? 0 : found->second;
    }
    std::string ThreadName(uint32_t threadId) const override {
        const auto found = threadNames_.find(threadId);
        return found == threadNames_.end() ? std::string() : found->second;
    }
    std::string ProcessName(uint32_t pid) const override;
    std::string DriverAt(uint64_t address) const override;

private:
    struct Driver {
        uint64_t base;
        std::string name;
    };
    std::unordered_map<uint32_t, uint32_t> threads_;
    std::unordered_map<uint32_t, std::string> threadNames_;  // the game's threads only
    std::unordered_map<uint32_t, std::string> processes_;
    std::vector<Driver> drivers_;  // sorted by base address
};

// File name of a running process, or "" if it cannot be read.
std::string ExeNameOf(uint32_t pid);

// Extra words for people: "svchost.exe" -> "svchost.exe (Windows Update)". Slower; use for culprits only.
std::string DescribeProcess(uint32_t pid, const std::string& name);
std::string DescribeDriver(const std::string& name);

}  // namespace gm
