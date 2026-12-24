// GameMonitor.exe: tray program that runs the monitor.
//
//   GameMonitor.exe               start monitoring (asks for administrator rights)
//   GameMonitor.exe --stop        stop a running monitor and wait for it to finish
//   GameMonitor.exe --no-elevate  start without administrator rights (tracing will fail; for tests)
#include "monitor.h"

#include <intrin.h>
#include <sddl.h>
#include <shellapi.h>

#include "../icons/icons.h"

namespace {

using namespace gm;

constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT_PTR kTickTimer = 1;
enum MenuId : UINT { kMenuOpen = 1, kMenuLogs, kMenuExit };

Monitor* g_monitor = nullptr;
SharedStatus* g_status = nullptr;
NOTIFYICONDATAW g_tray{};
UINT g_taskbarCreated = 0;
MonitorState g_shownState = MonitorState::Error;

bool IsElevated() {
    HANDLE token;
    TOKEN_ELEVATION elevation{};
    DWORD size;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
    CloseHandle(token);
    return elevation.TokenIsElevated != 0;
}

void EnablePrivilege(const wchar_t* name) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return;
    TOKEN_PRIVILEGES privileges{1};
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    LookupPrivilegeValueW(nullptr, name, &privileges.Privileges[0].Luid);
    AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr, nullptr);
    const DWORD error = GetLastError();
    CloseHandle(token);
    Log(error == ERROR_SUCCESS ? LogLevel::Info : LogLevel::Warn, "start", "privilege %s: %s",
        Utf8(name).c_str(), error == ERROR_SUCCESS ? "on" : ErrorText(error).c_str());
}

// Lets the normal-rights UI reach objects created by this elevated program.
class UiAccess {
public:
    explicit UiAccess(const wchar_t* rights) {
        const std::wstring sddl = std::wstring(L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OW)(A;;") + rights +
                                  L";;;IU)S:(ML;;NW;;;ME)";
        ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                             &attributes_.lpSecurityDescriptor, nullptr);
    }
    ~UiAccess() { LocalFree(attributes_.lpSecurityDescriptor); }
    SECURITY_ATTRIBUTES* Get() { return &attributes_; }

private:
    SECURITY_ATTRIBUTES attributes_{sizeof(attributes_)};
};

int RestartElevated() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    const HINSTANCE result = ShellExecuteW(nullptr, L"runas", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > 32 ? 0 : 1;
}

void LogSystem(const CpuPlacement& cpus) {
    int brand[12]{};
    for (int i = 0; i < 3; ++i) __cpuid(&brand[i * 4], static_cast<int>(0x80000002u + i));
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW version{sizeof(version)};
    if (const auto get = reinterpret_cast<RtlGetVersionFn>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))) {
        get(&version);
    }
    MEMORYSTATUSEX memory{sizeof(memory)};
    GlobalMemoryStatusEx(&memory);
    Log(LogLevel::Info, "start", "Windows build %lu, CPU %.48s, RAM %.0f GB", version.dwBuildNumber,
        reinterpret_cast<const char*>(brand), static_cast<double>(memory.ullTotalPhys) / 1073741824.0);
    std::string seen;
    DISPLAY_DEVICEW device{sizeof(device)};
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &device, 0); ++i) {
        const std::string name = Utf8(device.DeviceString);
        if ((device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) && seen.find(name) == std::string::npos) {
            seen += name;
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            EnumDisplaySettingsW(device.DeviceName, ENUM_CURRENT_SETTINGS, &mode);
            Log(LogLevel::Info, "start", "display on %s: %lux%lu at %lu Hz", name.c_str(), mode.dmPelsWidth,
                mode.dmPelsHeight, mode.dmDisplayFrequency);
        }
    }
    Log(LogLevel::Info, "start", "%s", cpus.description.c_str());
}

void UpdateTray() {
    SharedStatus now{};
    g_monitor->FillStatus(now);
    if (g_status) *g_status = now;

    std::wstring tip = L"Game Monitor: ";
    if (now.state == MonitorState::Error) tip += now.message;
    else if (now.state == MonitorState::Monitoring) tip += std::wstring(now.game) + L", " +
                                                           std::to_wstring(now.stutterCount) + L" stutters";
    else tip += L"waiting for a game";
    if (now.state == g_shownState && tip.substr(0, ARRAYSIZE(g_tray.szTip) - 1) == g_tray.szTip) return;
    wcsncpy_s(g_tray.szTip, tip.c_str(), _TRUNCATE);
    const HICON old = g_tray.hIcon;
    g_tray.hIcon = LoadAppIcon(now.state == MonitorState::Error        ? ICON_ERROR
                               : now.state == MonitorState::Monitoring ? ICON_APP
                                                                       : ICON_WAITING,
                               SM_CXSMICON);
    g_shownState = now.state;
    Shell_NotifyIconW(NIM_MODIFY, &g_tray);
    if (old) DestroyIcon(old);
}

void ShowBalloon(const wchar_t* title, const std::string& text, DWORD icon) {
    NOTIFYICONDATAW note = g_tray;
    note.uFlags = NIF_INFO;
    note.dwInfoFlags = icon;
    wcsncpy_s(note.szInfoTitle, title, _TRUNCATE);
    wcsncpy_s(note.szInfo, Wide(text).c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &note);
}

// Going through Explorer starts the target with normal rights instead of ours.
void OpenFromExplorer(const std::wstring& path) {
    ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"\"" + path + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_TIMER:
            g_monitor->Tick();
            UpdateTray();
            return 0;
        case kTrayMessage:
            if (LOWORD(lParam) == WM_LBUTTONDBLCLK) {
                OpenFromExplorer(ExeDir() + L"\\GameMonitorUI.exe");
            } else if (LOWORD(lParam) == WM_RBUTTONUP) {
                HMENU menu = CreatePopupMenu();
                AppendMenuW(menu, MF_STRING, kMenuOpen, L"Open stutter list");
                AppendMenuW(menu, MF_STRING, kMenuLogs, L"Open logs folder");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, kMenuExit, L"Stop and exit");
                SetMenuDefaultItem(menu, kMenuOpen, FALSE);
                POINT at;
                GetCursorPos(&at);
                SetForegroundWindow(window);
                TrackPopupMenu(menu, TPM_RIGHTBUTTON, at.x, at.y, 0, window, nullptr);
                PostMessageW(window, WM_NULL, 0, 0);
                DestroyMenu(menu);
            }
            return 0;
        case WM_COMMAND:
            if (LOWORD(wParam) == kMenuOpen) OpenFromExplorer(ExeDir() + L"\\GameMonitorUI.exe");
            if (LOWORD(wParam) == kMenuLogs) OpenFromExplorer(LogDir());
            if (LOWORD(wParam) == kMenuExit) PostQuitMessage(0);
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (wParam) g_monitor->Stop();
            return 0;
        default:
            if (message == g_taskbarCreated && g_taskbarCreated) {  // Explorer restarted
                Shell_NotifyIconW(NIM_ADD, &g_tray);
                return 0;
            }
            return DefWindowProcW(window, message, wParam, lParam);
    }
}

void CALLBACK OnForegroundChange(HWINEVENTHOOK, DWORD, HWND window, LONG, LONG, DWORD, DWORD) {
    g_monitor->OnForeground(window);
}

void StopTracesAfterCrash() {
    TraceSession::StopByName(kKernelSessionName);
    TraceSession::StopByName(kFrameSessionName);
}

int Run(HINSTANCE instance, HANDLE stopEvent) {
    const Config config = LoadConfig();
    LogOpen(config.logDir, L"monitor.log");
    InstallCrashHandler(StopTracesAfterCrash);
    Log(LogLevel::Info, "start", "==== Game Monitor %s started, pid %lu, administrator: %s ====", kVersion,
        GetCurrentProcessId(), IsElevated() ? "yes" : "NO");
    const CpuPlacement cpus = PlaceProcessOnQuietCores();
    LogSystem(cpus);
    Log(LogLevel::Info, "start", "logs in %s, target %s, spike x%.2f and +%.1f ms", Utf8(LogDir()).c_str(),
        config.targetExe.empty() ? "automatic" : config.targetExe.c_str(), config.spikeMultiplier,
        config.minExtraMs);
    EnablePrivilege(SE_SYSTEM_PROFILE_NAME);
    EnablePrivilege(SE_DEBUG_NAME);  // needed to see driver addresses on Windows 11 24H2 and later

    UiAccess readOnly(L"GR");
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, readOnly.Get(), PAGE_READWRITE, 0,
                                        sizeof(SharedStatus), kStatusSection);
    if (section) g_status = static_cast<SharedStatus*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0));
    if (!g_status) Log(LogLevel::Warn, "start", "no live status for the UI: %s", ErrorText(GetLastError()).c_str());

    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = L"GameMonitorTray";
    RegisterClassW(&windowClass);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"Game Monitor", WS_POPUP, 0, 0, 0, 0,
                                  nullptr, nullptr, instance, nullptr);
    ChangeWindowMessageFilterEx(window, g_taskbarCreated, MSGFLT_ALLOW, nullptr);

    Monitor monitor(config, cpus);
    g_monitor = &monitor;
    g_tray.cbSize = sizeof(g_tray);
    g_tray.hWnd = window;
    g_tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_tray.uCallbackMessage = kTrayMessage;
    g_tray.hIcon = LoadAppIcon(ICON_WAITING, SM_CXSMICON);
    g_shownState = MonitorState::WaitingForGame;
    wcscpy_s(g_tray.szTip, L"Game Monitor");
    Shell_NotifyIconW(NIM_ADD, &g_tray);

    if (monitor.Start()) {
        ShowBalloon(L"Game Monitor is running", "Start your game. Stutters are recorded in the background.", NIIF_INFO);
    } else {
        ShowBalloon(L"Game Monitor cannot start", monitor.Error(), NIIF_ERROR);
    }
    UpdateTray();
    HWINEVENTHOOK hook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                         OnForegroundChange, 0, 0, WINEVENT_OUTOFCONTEXT);
    if (!hook) Log(LogLevel::Warn, "start", "cannot watch for focus changes");
    SetCoalescableTimer(window, kTickTimer, 1000, nullptr, 100);

    for (bool running = true; running;) {
        if (MsgWaitForMultipleObjects(1, &stopEvent, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0) {
            Log(LogLevel::Info, "stop", "stop requested");
            break;
        }
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) running = false;
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }

    KillTimer(window, kTickTimer);
    if (hook) UnhookWinEvent(hook);
    monitor.Stop();
    Shell_NotifyIconW(NIM_DELETE, &g_tray);
    if (g_tray.hIcon) DestroyIcon(g_tray.hIcon);
    Log(LogLevel::Info, "stop", "==== stopped normally ====");
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR commandLine, int) {
    if (wcsstr(commandLine, L"--stop")) return StopRunningMonitor() ? 0 : 1;
    if (!IsElevated() && !wcsstr(commandLine, L"--no-elevate")) return RestartElevated();

    HANDLE instanceLock = CreateMutexW(nullptr, TRUE, kInstanceMutex);
    if (!instanceLock || GetLastError() == ERROR_ALREADY_EXISTS) return 0;  // already running
    UiAccess canStop(L"0x00100002");  // wait for it and set it, nothing else
    HANDLE stopEvent = CreateEventW(canStop.Get(), TRUE, FALSE, kStopEvent);
    if (!stopEvent) return 1;
    const int result = Run(instance, stopEvent);
    CloseHandle(stopEvent);
    ReleaseMutex(instanceLock);
    return result;
}
