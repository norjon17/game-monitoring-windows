// Shared by the monitor, the UI and the test programs.
#pragma once
#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "version.h"

namespace gm {

inline constexpr char kVersion[] = GM_VERSION;

// ---- Text and time ---------------------------------------------------------
std::string Utf8(std::wstring_view text);
std::wstring Wide(std::string_view text);
std::string Format(_Printf_format_string_ const char* format, ...);
std::string ErrorText(DWORD code);
std::string ToLower(std::string text);
std::wstring ExeDir();
void CreateFolders(const std::wstring& dir);  // including missing parents

uint64_t QpcNow();
uint64_t QpcFrequency();
double QpcToMs(uint64_t ticks);
std::string LocalTimeNow();                 // 2026-12-24 15:40:12.345
std::string LocalTimeFromQpc(uint64_t qpc);  // same format, for a recent QPC value

// ---- Logging ---------------------------------------------------------------
enum class LogLevel { Info, Warn, Error };

// Opens <dir>\<fileName>, creating the folder. Falls back to %LOCALAPPDATA%\GameMonitor\logs.
bool LogOpen(const std::wstring& dir, const wchar_t* fileName);
std::wstring LogDir();
void Log(LogLevel level, const char* area, _Printf_format_string_ const char* format, ...);

// Appends one line to a file in the log folder, writing `header` first if the file is new.
void AppendLine(const wchar_t* fileName, std::string_view header, std::string_view line);

// Writes crash details to the log and a crash-*.dmp file. `cleanup` runs first (may be null).
void InstallCrashHandler(void (*cleanup)());

// ---- Settings (config.ini in the install folder) ---------------------------
struct Config {
    std::wstring logDir;
    std::string targetExe;                 // empty = detect automatically
    std::vector<std::string> ignoredExes;  // lower case
    double spikeMultiplier = 1.8;
    double minExtraMs = 8.0;
};
Config LoadConfig(const std::wstring& dir = ExeDir());

// ---- CPU placement ---------------------------------------------------------
struct CpuPlacement {
    int logicalCpus = 0;
    int efficiencyCpus = 0;          // 0 when the CPU has only one kind of core
    std::vector<bool> isEfficiency;  // indexed by logical CPU
    std::string description;
};
// Prefers E-cores with low-power scheduling, otherwise lower priority on the normal cores.
CpuPlacement PlaceProcessOnQuietCores();

// ---- Monitor <-> UI --------------------------------------------------------
inline constexpr wchar_t kInstanceMutex[] = L"Local\\GameMonitor.Instance";
inline constexpr wchar_t kStopEvent[] = L"Local\\GameMonitor.Stop";
inline constexpr wchar_t kStatusSection[] = L"Local\\GameMonitor.Status";
inline constexpr wchar_t kStutterFile[] = L"stutters.tsv";
inline constexpr char kStutterHeader[] =
    "time\tgame\tkind\tframe_ms\tnormal_ms\tfps\tcause\tculprit\tconfidence\tsummary\tdetails";

// Asks a running monitor to stop and waits for it. True if none is running afterwards.
bool StopRunningMonitor();

enum class MonitorState : uint32_t { WaitingForGame, Monitoring, Error };

struct SharedStatus {
    uint32_t size;
    uint32_t monitorPid;
    MonitorState state;
    uint32_t stutterCount;
    float fps;
    float normalFrameMs;
    float selfCpuPercent;
    float selfMemoryMb;
    wchar_t game[64];
    wchar_t message[160];
};

}  // namespace gm
