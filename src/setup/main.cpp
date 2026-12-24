// GameMonitorSetup.exe: installs or removes Game Monitor for the current user. No administrator rights.
//
//   GameMonitorSetup.exe                ask, install, offer to open the program
//   GameMonitorSetup.exe /uninstall     ask, remove (logs are kept)
//   /quiet                              no questions; exit code 0 = done, 1 = failed (see setup.log),
//                                       2 = refused because a newer version is installed
//   /logs <folder>                      log folder for a new installation
//   /test <folder>                      do everything inside this folder instead of the real places
//
// There is only ever one copy per user: every version uses the same folder, the same shortcuts and the
// same entry in the list of installed apps. A copy of this file is installed as Uninstall.exe.
#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>

#include <compare>
#include <stdexcept>

#include "../common/common.h"
#include "../icons/icons.h"
#include "payload.h"

namespace {

using namespace gm;

struct Options {
    bool uninstall = false;
    bool quiet = false;
    std::wstring logs;
    std::wstring testRoot;
};

struct Places {
    std::wstring dir, startMenuLink, desktopLink, registryKey;
};

constexpr const wchar_t* kFiles[] = {L"GameMonitor.exe", L"GameMonitorUI.exe", L"Uninstall.exe", L"config.ini"};

[[noreturn]] void Fail(const std::string& what, DWORD error) {
    throw std::runtime_error(what + ": " + ErrorText(error));
}

Options ReadOptions() {
    Options options;
    for (int i = 1; i < __argc; ++i) {
        const std::wstring argument = __wargv[i];
        if (argument == L"/uninstall") options.uninstall = true;
        else if (argument == L"/quiet") options.quiet = true;
        else if (argument == L"/logs" && i + 1 < __argc) options.logs = __wargv[++i];
        else if (argument == L"/test" && i + 1 < __argc) options.testRoot = __wargv[++i];
        else throw std::runtime_error("Unknown option: " + Utf8(argument));
    }
    return options;
}

std::wstring KnownFolder(const KNOWNFOLDERID& id) {
    wchar_t* path = nullptr;
    const HRESULT result = SHGetKnownFolderPath(id, 0, nullptr, &path);
    const std::wstring folder = SUCCEEDED(result) ? path : L"";
    CoTaskMemFree(path);
    if (folder.empty()) Fail("Windows did not give a folder to install to", static_cast<DWORD>(result));
    return folder;
}

Places FindPlaces(const Options& options) {
    const std::wstring key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\GameMonitor";
    if (!options.testRoot.empty()) {
        const std::wstring& root = options.testRoot;
        return {root + L"\\Programs\\GameMonitor", root + L"\\StartMenu\\Game Monitor.lnk",
                root + L"\\Desktop\\Game Monitor.lnk", key + L"Test"};
    }
    return {KnownFolder(FOLDERID_LocalAppData) + L"\\Programs\\GameMonitor",
            KnownFolder(FOLDERID_Programs) + L"\\Game Monitor.lnk",
            KnownFolder(FOLDERID_Desktop) + L"\\Game Monitor.lnk", key};
}

std::wstring OwnPath() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path;
}

bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// ---- Installed version -----------------------------------------------------

struct Version {
    int parts[3]{};
    auto operator<=>(const Version&) const = default;
};

Version ParseVersion(const std::wstring& text) {
    Version version;
    swscanf_s(text.c_str(), L"%d.%d.%d", &version.parts[0], &version.parts[1], &version.parts[2]);
    return version;
}

// Empty if nothing is installed, "0.0.0" for copies from before versions were recorded.
std::wstring InstalledVersion(const Places& places) {
    const std::wstring program = places.dir + L"\\GameMonitorUI.exe";
    if (!Exists(program)) return {};
    // Asks the program file itself: the registry could be out of date.
    DWORD ignored;
    std::vector<BYTE> data(GetFileVersionInfoSizeW(program.c_str(), &ignored));
    VS_FIXEDFILEINFO* info = nullptr;
    UINT size = 0;
    if (!data.empty() && GetFileVersionInfoW(program.c_str(), 0, static_cast<DWORD>(data.size()), data.data()) &&
        VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &size) && size >= sizeof(*info)) {
        return std::to_wstring(HIWORD(info->dwFileVersionMS)) + L"." + std::to_wstring(LOWORD(info->dwFileVersionMS)) +
               L"." + std::to_wstring(HIWORD(info->dwFileVersionLS));
    }
    return L"0.0.0";
}

// Two setups at once could mix up their files.
class OnlySetup {
public:
    OnlySetup() : mutex_(CreateMutexW(nullptr, FALSE, L"Local\\GameMonitor.Setup")) {
        const DWORD result = WaitForSingleObject(mutex_, 1000);
        if (result != WAIT_OBJECT_0 && result != WAIT_ABANDONED) {
            throw std::runtime_error("Game Monitor Setup is already open.");
        }
    }
    ~OnlySetup() {
        ReleaseMutex(mutex_);
        CloseHandle(mutex_);
    }

private:
    HANDLE mutex_;
};

// ---- Steps -----------------------------------------------------------------

// Closes the results window if it runs from the folder we are about to change.
BOOL CALLBACK CloseIfInstalled(HWND window, LPARAM parameter) {
    wchar_t name[64];
    if (!GetClassNameW(window, name, ARRAYSIZE(name)) || wcscmp(name, L"GameMonitorUI") != 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return TRUE;
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    path.resize(QueryFullProcessImageNameW(process, 0, path.data(), &size) ? size : 0);
    const std::wstring& dir = *reinterpret_cast<const std::wstring*>(parameter);
    if (_wcsnicmp(path.c_str(), dir.c_str(), dir.size()) == 0) {
        PostMessageW(window, WM_CLOSE, 0, 0);
        WaitForSingleObject(process, 5000);
    }
    CloseHandle(process);
    return TRUE;
}

void CloseRunningPrograms(const std::wstring& dir) {
    if (Exists(dir + L"\\GameMonitor.exe") && !StopRunningMonitor()) {
        throw std::runtime_error("The running monitor did not stop. Right-click its tray icon, choose "
                                 "\"Stop and exit\", then try again.");
    }
    EnumWindows(CloseIfInstalled, reinterpret_cast<LPARAM>(&dir));
}

// Writes next to the target first, so a failure never leaves half a file behind.
void WriteWholeFile(const std::wstring& path, const void* data, DWORD size) {
    const std::wstring temporary = path + L".new";
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) Fail("Cannot write " + Utf8(temporary), GetLastError());
    DWORD written = 0;
    const bool ok = WriteFile(file, data, size, &written, nullptr) && written == size;
    const DWORD writeError = GetLastError();
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(temporary.c_str());
        Fail("Cannot write " + Utf8(temporary), writeError);
    }
    // The old program may need a moment to disappear after it was closed.
    for (int attempt = 0; !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING); ++attempt) {
        const DWORD error = GetLastError();
        if (attempt == 20) {
            DeleteFileW(temporary.c_str());
            Fail("Cannot replace " + Utf8(path), error);
        }
        Sleep(250);
    }
}

void Unpack(int id, const std::wstring& path) {
    HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    HGLOBAL loaded = found ? LoadResource(nullptr, found) : nullptr;
    if (!loaded) Fail("The setup file is damaged", GetLastError());
    WriteWholeFile(path, LockResource(loaded), SizeofResource(nullptr, found));
}

void WriteDefaultConfig(const std::wstring& path, const std::wstring& logs) {
    // UTF-16, because that is what Windows' ini functions need for non-English folder names.
    const std::wstring text =
        L"\xFEFF[GameMonitor]\r\n"
        L"; Where logs and results are written. Empty means %LOCALAPPDATA%\\GameMonitor\\logs\r\n"
        L"LogDir=" + logs + L"\r\n"
        L"; Leave empty to find the game automatically, or set one, for example: TargetExe=mygame.exe\r\n"
        L"TargetExe=\r\n"
        L"; Programs that are never treated as a game, separated by commas\r\n"
        L"IgnoreExes=\r\n"
        L"; A frame counts as a stutter when it takes this many times longer than normal...\r\n"
        L"SpikeMultiplier=1.8\r\n"
        L"; ...and at least this many milliseconds longer\r\n"
        L"MinExtraMs=8\r\n";
    WriteWholeFile(path, text.data(), static_cast<DWORD>(text.size() * sizeof(wchar_t)));
}

void CreateShortcut(const std::wstring& link, const std::wstring& target, const std::wstring& dir) {
    CreateFolders(link.substr(0, link.find_last_of(L'\\')));
    IShellLinkW* shortcut = nullptr;
    HRESULT result = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shortcut));
    if (SUCCEEDED(result)) {
        shortcut->SetPath(target.c_str());
        shortcut->SetWorkingDirectory(dir.c_str());
        shortcut->SetIconLocation(target.c_str(), 0);
        shortcut->SetDescription(L"Shows what made your game stutter");
        IPersistFile* file = nullptr;
        result = shortcut->QueryInterface(IID_PPV_ARGS(&file));
        if (SUCCEEDED(result)) {
            result = file->Save(link.c_str(), TRUE);
            file->Release();
        }
        shortcut->Release();
    }
    if (FAILED(result)) Fail("Cannot create the shortcut " + Utf8(link), static_cast<DWORD>(result));
}

// Makes the program appear in Windows' list of installed apps.
void Register(const Places& places, const Options& options) {
    HKEY key;
    const LSTATUS status = RegCreateKeyExW(HKEY_CURRENT_USER, places.registryKey.c_str(), 0, nullptr, 0, KEY_WRITE,
                                           nullptr, &key, nullptr);
    if (status != ERROR_SUCCESS) Fail("Cannot add the program to the list of installed apps", static_cast<DWORD>(status));
    const auto text = [&](const wchar_t* name, const std::wstring& value) {
        RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                       static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    };
    const auto number = [&](const wchar_t* name, DWORD value) {
        RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    };
    DWORD kilobytes = 0;
    for (const wchar_t* file : kFiles) {
        WIN32_FILE_ATTRIBUTE_DATA info{};
        GetFileAttributesExW((places.dir + L"\\" + file).c_str(), GetFileExInfoStandard, &info);
        kilobytes += info.nFileSizeLow / 1024;
    }
    std::wstring uninstall = L"\"" + places.dir + L"\\Uninstall.exe\" /uninstall";
    if (!options.testRoot.empty()) uninstall += L" /test \"" + options.testRoot + L"\"";
    text(L"DisplayName", options.testRoot.empty() ? L"Game Monitor" : L"Game Monitor (setup test)");
    text(L"DisplayVersion", Wide(kVersion));
    text(L"DisplayIcon", places.dir + L"\\GameMonitorUI.exe");
    text(L"Publisher", L"Game Monitor");
    text(L"InstallLocation", places.dir);
    text(L"UninstallString", uninstall);
    text(L"QuietUninstallString", uninstall + L" /quiet");
    number(L"EstimatedSize", kilobytes);
    number(L"NoModify", 1);
    number(L"NoRepair", 1);
    RegCloseKey(key);
}

// ---- Dialogs ---------------------------------------------------------------

// Shows a dialog with one action button. Returns true if it was clicked.
bool Ask(const std::wstring& heading, const std::wstring& text, const wchar_t* action, bool* checkbox = nullptr,
         bool warn = false) {
    const TASKDIALOG_BUTTON button{IDOK, action};
    TASKDIALOGCONFIG dialog{sizeof(dialog)};
    dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_USE_HICON_MAIN | TDF_SIZE_TO_CONTENT;
    if (checkbox && *checkbox) dialog.dwFlags |= TDF_VERIFICATION_FLAG_CHECKED;
    dialog.hMainIcon = LoadAppIcon(ICON_APP, SM_CXICON);
    dialog.pszWindowTitle = L"Game Monitor Setup";
    dialog.pszMainInstruction = heading.c_str();
    dialog.pszContent = text.c_str();
    dialog.cButtons = 1;
    dialog.pButtons = &button;
    dialog.nDefaultButton = warn ? IDCLOSE : IDOK;
    dialog.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    if (checkbox) dialog.pszVerificationText = L"Put a shortcut on the desktop";
    int clicked = 0;
    BOOL checked = FALSE;
    TaskDialogIndirect(&dialog, &clicked, nullptr, &checked);
    if (checkbox) *checkbox = checked != FALSE;
    return clicked == IDOK;
}

// ---- Install and remove ----------------------------------------------------

int Install(const Options& options, const Places& places) {
    const OnlySetup only;
    const std::wstring own = Wide(kVersion);
    const std::wstring installed = InstalledVersion(places);
    const bool unversioned = installed == L"0.0.0";
    const auto order = ParseVersion(installed) <=> ParseVersion(own);
    const bool downgrade = !installed.empty() && order > 0;

    // A new installation gets a desktop shortcut unless unticked. After that, keep what the user chose.
    bool desktop = installed.empty() || unversioned || Exists(places.desktopLink);
    if (options.quiet) {
        desktop = Exists(places.desktopLink);
        if (downgrade) {
            LogOpen(LoadConfig(places.dir).logDir, L"setup.log");
            Log(LogLevel::Warn, "setup", "refused: %s is installed and this is the older %s", Utf8(installed).c_str(), kVersion);
            return 2;
        }
    } else {
        std::wstring heading = L"Install Game Monitor " + own + L"?";
        std::wstring text = L"It shows which program or driver makes your game stutter.";
        const wchar_t* action = L"Install";
        if (!installed.empty()) {
            const std::wstring now = unversioned ? L"an earlier version" : L"version " + installed;
            text = L"You have " + now + L". It will be replaced, so there is only one copy.\nYour settings and results are kept.";
            if (downgrade) {
                heading = L"A newer version is already installed";
                text = L"You have version " + installed + L". This setup file has the older version " + own +
                       L".\nYour settings and results are kept either way.";
                action = L"Go back to the older version";
            } else if (order == 0) {
                heading = L"Game Monitor " + own + L" is already installed";
                text = L"You can install it again to repair it. There will still be only one copy.\n"
                       L"Your settings and results are kept.";
                action = L"Reinstall";
            } else {
                heading = L"Update Game Monitor to " + own + L"?";
                action = L"Update";
            }
        }
        if (!Ask(heading, text + L"\n\nFolder: " + places.dir, action, &desktop, downgrade)) return 0;
    }

    CreateFolders(places.dir);
    const std::wstring config = places.dir + L"\\config.ini";
    if (!Exists(config)) WriteDefaultConfig(config, options.logs);
    LogOpen(LoadConfig(places.dir).logDir, L"setup.log");
    Log(LogLevel::Info, "setup", "installing %s in %s, before: %s", kVersion, Utf8(places.dir).c_str(),
        installed.empty() ? "not installed" : unversioned ? "a version without a number" : Utf8(installed).c_str());

    CloseRunningPrograms(places.dir);
    Unpack(PAYLOAD_MONITOR, places.dir + L"\\GameMonitor.exe");
    Unpack(PAYLOAD_UI, places.dir + L"\\GameMonitorUI.exe");
    if (_wcsicmp(OwnPath().c_str(), (places.dir + L"\\Uninstall.exe").c_str()) != 0 &&
        !CopyFileW(OwnPath().c_str(), (places.dir + L"\\Uninstall.exe").c_str(), FALSE)) {
        Fail("Cannot write Uninstall.exe", GetLastError());
    }
    const std::wstring program = places.dir + L"\\GameMonitorUI.exe";
    CreateShortcut(places.startMenuLink, program, places.dir);
    if (desktop) CreateShortcut(places.desktopLink, program, places.dir);
    else DeleteFileW(places.desktopLink.c_str());
    Register(places, options);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);  // refresh remembered icons
    Log(LogLevel::Info, "setup", "done");

    if (!options.quiet && Ask(L"Game Monitor " + own + L" is ready", L"You can find it in the Start menu.", L"Open Game Monitor")) {
        ShellExecuteW(nullptr, L"open", program.c_str(), nullptr, places.dir.c_str(), SW_SHOWNORMAL);
    }
    return 0;
}

// A running program cannot delete itself, so Uninstall.exe continues from a copy in the temp folder.
bool ContinueFromTemp(const Options& options, const Places& places) {
    if (_wcsicmp(OwnPath().c_str(), (places.dir + L"\\Uninstall.exe").c_str()) != 0) return false;
    wchar_t temp[MAX_PATH + 1];
    GetTempPathW(ARRAYSIZE(temp), temp);
    const std::wstring copy = std::wstring(temp) + L"GameMonitorUninstall.exe";
    if (!CopyFileW(OwnPath().c_str(), copy.c_str(), FALSE)) Fail("Cannot prepare the removal", GetLastError());
    std::wstring command = L"\"" + copy + L"\" /uninstall";
    if (options.quiet) command += L" /quiet";
    if (!options.testRoot.empty()) command += L" /test \"" + options.testRoot + L"\"";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    // The temp folder as working folder: ours could not be removed while in use.
    if (!CreateProcessW(copy.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, temp, &startup, &process)) {
        Fail("Cannot start the removal", GetLastError());
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

int Uninstall(const Options& options, const Places& places) {
    if (ContinueFromTemp(options, places)) return 0;
    const OnlySetup only;
    if (!options.quiet && !Ask(L"Remove Game Monitor?", L"Your logs and results are kept.", L"Remove")) return 0;
    LogOpen(LoadConfig(places.dir).logDir, L"setup.log");
    Log(LogLevel::Info, "setup", "removing %s", Utf8(places.dir).c_str());
    CloseRunningPrograms(places.dir);

    // Only files that belong to us, so nothing the user put there is lost.
    for (const wchar_t* file : kFiles) {
        const std::wstring path = places.dir + L"\\" + file;
        for (int attempt = 0; !DeleteFileW(path.c_str()); ++attempt) {
            const DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) break;
            if (attempt == 20) Fail("Cannot delete " + Utf8(path), error);
            Sleep(250);
        }
    }
    RemoveDirectoryW(places.dir.c_str());  // stays if it still holds other files
    DeleteFileW(places.startMenuLink.c_str());
    DeleteFileW(places.desktopLink.c_str());
    RegDeleteTreeW(HKEY_CURRENT_USER, places.registryKey.c_str());
    Log(LogLevel::Info, "setup", "removed");
    if (!options.quiet) {
        MessageBoxW(nullptr, (L"Game Monitor was removed. Your logs are still in:\n" + LogDir()).c_str(),
                    L"Game Monitor Setup", MB_ICONINFORMATION);
    }
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR commandLine, int) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    try {
        const Options options = ReadOptions();
        const Places places = FindPlaces(options);
        return options.uninstall ? Uninstall(options, places) : Install(options, places);
    } catch (const std::exception& error) {
        Log(LogLevel::Error, "setup", "%s", error.what());
        if (!wcsstr(commandLine, L"/quiet")) {
            MessageBoxW(nullptr, Wide(error.what()).c_str(), L"Game Monitor Setup", MB_ICONERROR);
        }
        return 1;
    }
}
