#include "common.h"

#include <dbghelp.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>

namespace gm {

// ---- Text and time ---------------------------------------------------------

std::string Utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
    std::string out(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size,
                        nullptr, nullptr);
    return out;
}

std::wstring Wide(std::string_view text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0);
    std::wstring out(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

static std::string FormatV(const char* format, va_list args) {
    va_list copy;
    va_copy(copy, args);
    const int size = vsnprintf(nullptr, 0, format, copy);
    va_end(copy);
    if (size <= 0) return {};
    std::string out(size, '\0');
    vsnprintf(out.data(), out.size() + 1, format, args);
    return out;
}

std::string Format(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::string out = FormatV(format, args);
    va_end(args);
    return out;
}

std::string ErrorText(DWORD code) {
    if (code == ERROR_SUCCESS) return "ok";
    wchar_t* text = nullptr;
    // English first so logs read the same on every PC; fall back to the system language.
    constexpr DWORD kFlags =
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    if (!FormatMessageW(kFlags, nullptr, code, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US),
                        reinterpret_cast<wchar_t*>(&text), 0, nullptr)) {
        FormatMessageW(kFlags, nullptr, code, 0, reinterpret_cast<wchar_t*>(&text), 0, nullptr);
    }
    std::string message = text ? Utf8(text) : "no description";
    LocalFree(text);
    while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) message.pop_back();
    return Format("error %lu (%s)", code, message.c_str());
}

std::string ToLower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return text;
}

std::wstring ExeDir() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path.substr(0, path.find_last_of(L'\\'));
}

void CreateFolders(const std::wstring& dir) {
    for (size_t i = dir.find(L'\\', 3); i != std::wstring::npos; i = dir.find(L'\\', i + 1)) {
        CreateDirectoryW(dir.substr(0, i).c_str(), nullptr);
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

uint64_t QpcNow() {
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return static_cast<uint64_t>(value.QuadPart);
}

uint64_t QpcFrequency() {
    static const uint64_t frequency = [] {
        LARGE_INTEGER value;
        QueryPerformanceFrequency(&value);
        return static_cast<uint64_t>(value.QuadPart);
    }();
    return frequency;
}

double QpcToMs(uint64_t ticks) {
    return static_cast<double>(ticks) * 1000.0 / static_cast<double>(QpcFrequency());
}

static std::string FormatFileTime(uint64_t fileTimeUtc) {
    FILETIME utc{static_cast<DWORD>(fileTimeUtc), static_cast<DWORD>(fileTimeUtc >> 32)};
    SYSTEMTIME utcParts{}, local{};
    FileTimeToSystemTime(&utc, &utcParts);
    SystemTimeToTzSpecificLocalTime(nullptr, &utcParts, &local);
    return Format("%04d-%02d-%02d %02d:%02d:%02d.%03d", local.wYear, local.wMonth, local.wDay,
                  local.wHour, local.wMinute, local.wSecond, local.wMilliseconds);
}

static uint64_t FileTimeNow() {
    FILETIME now;
    GetSystemTimePreciseAsFileTime(&now);
    return (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
}

std::string LocalTimeNow() { return FormatFileTime(FileTimeNow()); }

std::string LocalTimeFromQpc(uint64_t qpc) {
    const double agoMs = (static_cast<double>(QpcNow()) - static_cast<double>(qpc)) * 1000.0 /
                         static_cast<double>(QpcFrequency());
    return FormatFileTime(FileTimeNow() - static_cast<int64_t>(agoMs * 10000.0));
}

// ---- Logging ---------------------------------------------------------------

namespace {
constexpr LONGLONG kMaxLogBytes = 4 * 1024 * 1024;
SRWLOCK g_logLock = SRWLOCK_INIT;
HANDLE g_logFile = INVALID_HANDLE_VALUE;
std::wstring g_logDir;
void (*g_crashCleanup)() = nullptr;

// Keeps one older copy so a long session cannot fill the disk.
void RotateIfLarge(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) return;
    const LONGLONG size = (static_cast<LONGLONG>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    if (size > kMaxLogBytes) {
        MoveFileExW(path.c_str(), (path + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

HANDLE OpenForAppend(const std::wstring& path) {
    return CreateFileW(path.c_str(), FILE_APPEND_DATA,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

LONG WINAPI OnCrash(EXCEPTION_POINTERS* info) {
    static LONG entered = 0;
    if (InterlockedExchange(&entered, 1)) return EXCEPTION_EXECUTE_HANDLER;

    HMODULE module = nullptr;
    wchar_t moduleName[MAX_PATH] = L"?";
    void* const address = info->ExceptionRecord->ExceptionAddress;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<const wchar_t*>(address), &module)) {
        GetModuleFileNameW(module, moduleName, MAX_PATH);
    }
    // Written without the lock or the heap: either may be the thing that broke.
    char line[512];
    const int length = _snprintf_s(
        line, _TRUNCATE, "CRASH code 0x%08lX at %ls+0x%llX thread %lu\r\n",
        info->ExceptionRecord->ExceptionCode, moduleName,
        static_cast<unsigned long long>(reinterpret_cast<char*>(address) -
                                        reinterpret_cast<char*>(module)),
        GetCurrentThreadId());
    DWORD written;
    if (length > 0) WriteFile(g_logFile, line, static_cast<DWORD>(length), &written, nullptr);

    if (g_crashCleanup) g_crashCleanup();

    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t path[MAX_PATH];
    _snwprintf_s(path, _TRUNCATE, L"%s\\crash-%04d%02d%02d-%02d%02d%02d.dmp", g_logDir.c_str(),
                 now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION details{GetCurrentThreadId(), info, FALSE};
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, MiniDumpNormal, &details,
                          nullptr, nullptr);
        CloseHandle(file);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}
}  // namespace

bool LogOpen(const std::wstring& dir, const wchar_t* fileName) {
    std::vector<std::wstring> candidates;
    if (!dir.empty()) candidates.push_back(dir);
    wchar_t local[MAX_PATH];
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
        candidates.push_back(std::wstring(local) + L"\\GameMonitor\\logs");
    }
    for (const std::wstring& candidate : candidates) {
        CreateFolders(candidate);
        const std::wstring path = candidate + L"\\" + fileName;
        RotateIfLarge(path);
        g_logFile = OpenForAppend(path);
        if (g_logFile != INVALID_HANDLE_VALUE) {
            g_logDir = candidate;
            if (!dir.empty() && candidate != dir) {
                Log(LogLevel::Warn, "log", "could not write to %s, using this folder instead",
                    Utf8(dir).c_str());
            }
            return true;
        }
    }
    return false;
}

std::wstring LogDir() { return g_logDir; }

void Log(LogLevel level, const char* area, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const std::string message = FormatV(format, args);
    va_end(args);
    static constexpr const char* kNames[] = {"INFO ", "WARN ", "ERROR"};
    const std::string line = LocalTimeNow() + " " + kNames[static_cast<int>(level)] + " [" + area +
                             "] " + message + "\r\n";
    AcquireSRWLockExclusive(&g_logLock);
    DWORD written;
    WriteFile(g_logFile, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    ReleaseSRWLockExclusive(&g_logLock);
}

void AppendLine(const wchar_t* fileName, std::string_view header, std::string_view line) {
    const std::wstring path = g_logDir + L"\\" + fileName;
    RotateIfLarge(path);
    HANDLE file = OpenForAppend(path);
    if (file == INVALID_HANDLE_VALUE) {
        Log(LogLevel::Error, "log", "cannot write %s: %s", Utf8(path).c_str(),
            ErrorText(GetLastError()).c_str());
        return;
    }
    LARGE_INTEGER size{};
    GetFileSizeEx(file, &size);
    std::string text;
    if (size.QuadPart == 0) text.append(header).append("\r\n");
    text.append(line).append("\r\n");
    DWORD written;
    WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(file);
}

void InstallCrashHandler(void (*cleanup)()) {
    g_crashCleanup = cleanup;
    SetUnhandledExceptionFilter(OnCrash);
}

// ---- Settings --------------------------------------------------------------

static std::wstring ReadSetting(const std::wstring& file, const wchar_t* key, const wchar_t* fallback) {
    wchar_t value[2048];
    GetPrivateProfileStringW(L"GameMonitor", key, fallback, value, ARRAYSIZE(value), file.c_str());
    return value;
}

static double ReadNumber(const std::wstring& file, const wchar_t* key, double fallback, double low,
                         double high) {
    const std::wstring text = ReadSetting(file, key, L"");
    if (text.empty()) return fallback;
    const double value = _wtof(text.c_str());
    return value >= low && value <= high ? value : fallback;
}

Config LoadConfig(const std::wstring& dir) {
    const std::wstring file = dir + L"\\config.ini";
    Config config;
    config.logDir = ReadSetting(file, L"LogDir", L"");
    config.targetExe = ToLower(Utf8(ReadSetting(file, L"TargetExe", L"")));
    config.spikeMultiplier = ReadNumber(file, L"SpikeMultiplier", 1.8, 1.2, 10.0);
    config.minExtraMs = ReadNumber(file, L"MinExtraMs", 8.0, 1.0, 500.0);

    std::string list = ToLower(Utf8(ReadSetting(file, L"IgnoreExes", L"")));
    list += ",explorer.exe,dwm.exe,searchhost.exe,startmenuexperiencehost.exe,"
            "shellexperiencehost.exe,applicationframehost.exe,taskmgr.exe,gamemonitorui.exe,"
            "gamemonitor.exe,chrome.exe,msedge.exe,firefox.exe,brave.exe,opera.exe,code.exe,"
            "devenv.exe,discord.exe,steam.exe,steamwebhelper.exe,epicgameslauncher.exe,"
            "obs64.exe,vlc.exe,mpc-hc64.exe,windowsterminal.exe,systemsettings.exe,";
    for (size_t start = 0, end; (end = list.find(',', start)) != std::string::npos; start = end + 1) {
        std::string name = list.substr(start, end - start);
        name.erase(0, name.find_first_not_of(' '));
        name.erase(name.find_last_not_of(' ') + 1);
        if (!name.empty()) config.ignoredExes.push_back(std::move(name));
    }
    return config;
}

// ---- CPU placement ---------------------------------------------------------

CpuPlacement PlaceProcessOnQuietCores() {
    CpuPlacement result;
    ULONG bytes = 0;
    GetSystemCpuSetInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    std::vector<BYTE> buffer(bytes);
    if (!bytes ||
        !GetSystemCpuSetInformation(reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buffer.data()),
                                    bytes, &bytes, GetCurrentProcess(), 0)) {
        result.description = "could not read CPU layout: " + ErrorText(GetLastError());
        return result;
    }

    struct Cpu { ULONG id; int index; BYTE efficiencyClass; };
    std::vector<Cpu> cpus;
    BYTE highest = 0;
    for (ULONG offset = 0; offset < bytes;) {
        const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(&buffer[offset]);
        if (info->Type == CpuSetInformation) {
            const auto& set = info->CpuSet;
            cpus.push_back({set.Id, set.Group * 64 + set.LogicalProcessorIndex, set.EfficiencyClass});
            highest = (std::max)(highest, set.EfficiencyClass);
        }
        offset += info->Size;
    }

    result.logicalCpus = static_cast<int>(cpus.size());
    std::vector<ULONG> efficiencyIds;
    std::string list;
    for (const Cpu& cpu : cpus) {
        if (cpu.index >= static_cast<int>(result.isEfficiency.size())) {
            result.isEfficiency.resize(cpu.index + 1);
        }
        if (cpu.efficiencyClass < highest) {
            result.isEfficiency[cpu.index] = true;
            efficiencyIds.push_back(cpu.id);
            list += (list.empty() ? "" : ",") + std::to_string(cpu.index);
        }
    }

    // Lower priority everywhere: the game must win whenever both want the same core.
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    if (efficiencyIds.empty()) {
        result.description = Format("%d logical CPUs, no separate E-cores: using normal cores at "
                                    "below-normal priority", result.logicalCpus);
        return result;
    }

    if (!SetProcessDefaultCpuSets(GetCurrentProcess(), efficiencyIds.data(),
                                  static_cast<ULONG>(efficiencyIds.size()))) {
        result.description = "E-cores found but not usable: " + ErrorText(GetLastError());
        return result;
    }
    result.efficiencyCpus = static_cast<int>(efficiencyIds.size());
    PROCESS_POWER_THROTTLING_STATE power{};
    power.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    power.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    power.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    const bool eco = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &power,
                                           sizeof(power)) != 0;
    result.description = Format("%d logical CPUs, using E-cores %s, efficiency mode %s",
                                result.logicalCpus, list.c_str(), eco ? "on" : "not available");
    return result;
}

// ---- Monitor <-> UI --------------------------------------------------------

bool StopRunningMonitor() {
    HANDLE stop = OpenEventW(EVENT_MODIFY_STATE, FALSE, kStopEvent);
    if (!stop) return GetLastError() == ERROR_FILE_NOT_FOUND;
    SetEvent(stop);
    CloseHandle(stop);
    for (int i = 0; i < 150; ++i) {  // up to 15 s
        HANDLE running = OpenEventW(SYNCHRONIZE, FALSE, kStopEvent);
        if (!running) return true;
        CloseHandle(running);
        Sleep(100);
    }
    return false;
}

}  // namespace gm
