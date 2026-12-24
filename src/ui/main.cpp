// GameMonitorUI.exe: shows recorded stutters. Reads files only, so it can be closed at any time.
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <map>

#include "../common/common.h"
#include "../icons/icons.h"

namespace {

using namespace gm;

enum Id : int { kStartStop = 100, kOpenLogs, kList, kDetails, kStatusText };
constexpr UINT_PTR kRefreshTimer = 1;
constexpr size_t kMaxRows = 1000;
enum Field { kTime, kGame, kKind, kFrameMs, kNormalMs, kFps, kCause, kCulprit, kConfidence, kSummary, kMore, kFieldCount };

struct Row {
    std::vector<std::wstring> fields;
};

HWND g_window, g_status, g_startStop, g_openLogs, g_list, g_details;
HFONT g_font;
UINT g_dpi = 96;
std::vector<Row> g_rows;  // oldest first
std::string g_partialLine;
LONGLONG g_readUpTo = 0;
bool g_running = false;
uint64_t g_startClickedAt = 0;

int Scale(int value) { return MulDiv(value, static_cast<int>(g_dpi), 96); }

const wchar_t* ConfidenceWord(const std::wstring& value) {
    const double confidence = _wtof(value.c_str());
    return confidence >= 0.7 ? L"High" : confidence >= 0.4 ? L"Medium" : L"Low";
}

// ---- Data ------------------------------------------------------------------

bool AddLine(const std::string& line) {
    Row row;
    const std::wstring text = Wide(line);
    for (size_t start = 0;;) {
        const size_t tab = text.find(L'\t', start);
        row.fields.push_back(text.substr(start, tab == std::wstring::npos ? tab : tab - start));
        if (tab == std::wstring::npos) break;
        start = tab + 1;
    }
    if (row.fields.size() != kFieldCount || row.fields[kTime] == L"time") return false;
    g_rows.push_back(std::move(row));
    return true;
}

// Reads what was added to stutters.tsv since the last call. Returns the number of new rows.
int ReadNewRows() {
    const std::wstring path = LogDir() + L"\\" + kStutterFile;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER size{};
    GetFileSizeEx(file, &size);
    int added = 0;
    if (size.QuadPart < g_readUpTo) {  // the monitor started a new file
        g_readUpTo = 0;
        g_partialLine.clear();
    }
    if (size.QuadPart > g_readUpTo) {
        std::string data(static_cast<size_t>(size.QuadPart - g_readUpTo), '\0');
        LARGE_INTEGER from;
        from.QuadPart = g_readUpTo;
        DWORD read = 0;
        SetFilePointerEx(file, from, nullptr, FILE_BEGIN);
        ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &read, nullptr);
        data.resize(read);
        g_readUpTo += read;
        g_partialLine += data;
        size_t start = 0;
        for (size_t end; (end = g_partialLine.find('\n', start)) != std::string::npos; start = end + 1) {
            std::string line = g_partialLine.substr(start, end - start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            added += AddLine(line);
        }
        g_partialLine.erase(0, start);
    }
    CloseHandle(file);
    if (g_rows.size() > kMaxRows) g_rows.erase(g_rows.begin(), g_rows.end() - kMaxRows);
    return added;
}

const Row* SelectedRow() {
    const int index = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    return index >= 0 && index < static_cast<int>(g_rows.size()) ? &g_rows[g_rows.size() - 1 - index] : nullptr;
}

// ---- Display ---------------------------------------------------------------

void ShowDetails() {
    std::wstring text;
    if (const Row* row = SelectedRow()) {
        const auto& f = row->fields;
        text = f[kKind] + L" in " + f[kGame] + L" at " + f[kTime] + L"\r\nThis frame took " + f[kFrameMs] +
               L" ms. Normal is " + f[kNormalMs] + L" ms.\r\n\r\nMost likely cause: " + f[kCulprit] + L"\r\n" +
               f[kSummary] + L".\r\nCertainty: " + ConfidenceWord(f[kConfidence]) + L"\r\n\r\n";
        std::wstring more = f[kMore];
        for (size_t at; (at = more.find(L" | ")) != std::wstring::npos;) more.replace(at, 3, L"\r\n");
        text += more;
    } else if (g_rows.empty()) {
        text = L"No stutters recorded yet.\r\n\r\n1. Click Start monitoring and accept the Windows prompt.\r\n"
               L"2. Play your game. You can close this window.\r\n3. Come back here after a stutter.";
    } else {
        std::map<std::wstring, int> counts;
        for (const Row& r : g_rows) ++counts[r.fields[kGame] + L": " + r.fields[kCulprit]];
        std::vector<std::pair<int, std::wstring>> sorted;
        for (const auto& [cause, count] : counts) sorted.emplace_back(count, cause);
        std::sort(sorted.rbegin(), sorted.rend());
        text = L"Most common causes in this list. One that repeats is worth acting on.\r\n\r\n";
        for (size_t i = 0; i < sorted.size() && i < 10; ++i) {
            text += std::to_wstring(sorted[i].first) + L" x  " + sorted[i].second + L"\r\n";
        }
        text += L"\r\nSelect a stutter above to see its details.";
    }
    static std::wstring shown;
    if (text == shown) return;  // keeps the scroll position
    shown = text;
    SetWindowTextW(g_details, text.c_str());
}

void ShowStatus() {
    HANDLE stop = OpenEventW(SYNCHRONIZE, FALSE, kStopEvent);
    const bool running = stop != nullptr;
    if (stop) CloseHandle(stop);

    std::wstring text = L"Not monitoring.";
    if (running) {
        text = L"Monitoring.";
        if (HANDLE section = OpenFileMappingW(FILE_MAP_READ, FALSE, kStatusSection)) {
            if (const auto* s = static_cast<const SharedStatus*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0))) {
                const SharedStatus now = *s;
                UnmapViewOfFile(s);
                if (now.size == sizeof(SharedStatus)) {
                    if (now.state == MonitorState::Error) text = std::wstring(L"Problem: ") + now.message;
                    else if (now.state == MonitorState::WaitingForGame) text = L"Waiting for a game to start.";
                    else text = Wide(Format("Watching %s: %.0f FPS, %u stutters so far.", Utf8(now.game).c_str(), now.fps, now.stutterCount));
                    text += Wide(Format("   This tool uses %.1f%% CPU, %.0f MB RAM.", now.selfCpuPercent, now.selfMemoryMb));
                }
            }
            CloseHandle(section);
        }
    } else if (g_startClickedAt && GetTickCount64() - g_startClickedAt < 10000) {
        text = L"Starting...";
    }
    wchar_t shown[512];
    GetWindowTextW(g_status, shown, ARRAYSIZE(shown));
    if (text != shown) SetWindowTextW(g_status, text.c_str());
    if (running != g_running) {
        g_running = running;
        SetWindowTextW(g_startStop, running ? L"Stop monitoring" : L"Start monitoring");
    }
}

void Refresh() {
    ShowStatus();
    if (const int added = ReadNewRows()) {
        // Newest is on top, so existing rows move down. Keep the same stutter selected.
        const int selected = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
        ListView_SetItemCountEx(g_list, static_cast<int>(g_rows.size()), LVSICF_NOSCROLL);
        if (selected >= 0) {
            ListView_SetItemState(g_list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
            ListView_SetItemState(g_list, selected + added, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }
        InvalidateRect(g_list, nullptr, FALSE);
        ShowDetails();
    }
}

void StartOrStop() {
    if (g_running) {
        if (HANDLE stop = OpenEventW(EVENT_MODIFY_STATE, FALSE, kStopEvent)) {
            SetEvent(stop);
            CloseHandle(stop);
            Log(LogLevel::Info, "ui", "asked the monitor to stop");
        } else {
            Log(LogLevel::Error, "ui", "cannot stop the monitor: %s", ErrorText(GetLastError()).c_str());
        }
        return;
    }
    const std::wstring exe = ExeDir() + L"\\GameMonitor.exe";
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(g_window, L"runas", exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32) {
        g_startClickedAt = GetTickCount64();
        Log(LogLevel::Info, "ui", "started the monitor");
    } else {
        const DWORD error = GetLastError();
        Log(LogLevel::Error, "ui", "cannot start the monitor: %s", ErrorText(error).c_str());
        if (error != ERROR_CANCELLED) {
            MessageBoxW(g_window, Wide("The monitor could not start: " + ErrorText(error)).c_str(), L"Game Monitor", MB_ICONERROR);
        }
    }
    ShowStatus();
}

// ---- Window ----------------------------------------------------------------

void Layout() {
    RECT area;
    GetClientRect(g_window, &area);
    const int gap = Scale(10), buttonWidth = Scale(130), buttonHeight = Scale(28);
    const int width = area.right - 2 * gap;
    const int top = gap + buttonHeight + gap;
    const int detailsHeight = (std::max)(Scale(120), static_cast<int>(area.bottom) * 38 / 100);
    const int listHeight = (std::max)(Scale(80), static_cast<int>(area.bottom) - top - detailsHeight - 2 * gap);
    MoveWindow(g_status, gap, gap + Scale(5), (std::max)(0, width - 2 * buttonWidth - 2 * gap), buttonHeight - Scale(5), TRUE);
    MoveWindow(g_startStop, area.right - gap - buttonWidth, gap, buttonWidth, buttonHeight, TRUE);
    MoveWindow(g_openLogs, area.right - 2 * (gap + buttonWidth), gap, buttonWidth, buttonHeight, TRUE);
    MoveWindow(g_list, gap, top, width, listHeight, TRUE);
    MoveWindow(g_details, gap, top + listHeight + gap, width, detailsHeight, TRUE);
}

void ApplyFont() {
    NONCLIENTMETRICSW metrics{sizeof(metrics)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, g_dpi);
    const HFONT old = g_font;
    g_font = CreateFontIndirectW(&metrics.lfMessageFont);
    for (HWND child : {g_status, g_startStop, g_openLogs, g_list, g_details}) SetWindowFont(child, g_font, TRUE);
    if (old) DeleteObject(old);
}

void SetColumnWidths() {
    static constexpr int kWidths[] = {150, 160, 90, 80, 330, 75};
    for (int i = 0; i < static_cast<int>(ARRAYSIZE(kWidths)); ++i) ListView_SetColumnWidth(g_list, i, Scale(kWidths[i]));
}

void CreateControls(HINSTANCE instance) {
    const auto create = [&](const wchar_t* type, const wchar_t* text, DWORD style, DWORD exStyle, int id) {
        return CreateWindowExW(exStyle, type, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g_window,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
    };
    g_status = create(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX, 0, kStatusText);
    g_openLogs = create(L"BUTTON", L"Open logs folder", WS_TABSTOP, 0, kOpenLogs);
    g_startStop = create(L"BUTTON", L"Start monitoring", WS_TABSTOP, 0, kStartStop);
    g_list = create(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                    WS_EX_CLIENTEDGE, kList);
    g_details = create(L"EDIT", L"", WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                       WS_EX_CLIENTEDGE, kDetails);
    ListView_SetExtendedListViewStyle(g_list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    static constexpr const wchar_t* kTitles[] = {L"Time", L"Game", L"What", L"Length", L"Most likely cause", L"Certainty"};
    for (int i = 0; i < static_cast<int>(ARRAYSIZE(kTitles)); ++i) {
        LVCOLUMNW column{LVCF_TEXT | LVCF_FMT, i == 3 ? LVCFMT_RIGHT : LVCFMT_LEFT};
        column.pszText = const_cast<wchar_t*>(kTitles[i]);
        ListView_InsertColumn(g_list, i, &column);
    }
    ApplyFont();
    SetColumnWidths();
}

void FillCell(LVITEMW& item) {
    if (!(item.mask & LVIF_TEXT) || item.iItem < 0 || item.iItem >= static_cast<int>(g_rows.size())) return;
    const auto& f = g_rows[g_rows.size() - 1 - item.iItem].fields;
    std::wstring text;
    switch (item.iSubItem) {
        case 0: text = f[kTime].substr(0, 19); break;
        case 1: text = f[kGame]; break;
        case 2: text = f[kKind]; break;
        case 3: text = f[kKind] == L"FPS drop" ? f[kFps] + L" FPS" : f[kFrameMs] + L" ms"; break;
        case 4: text = f[kCulprit] == L"game"      ? L"The game itself"
                       : f[kCulprit] == L"unknown" ? L"Not clear"
                                                   : f[kCulprit]; break;
        case 5: text = ConfidenceWord(f[kConfidence]); break;
    }
    wcsncpy_s(item.pszText, item.cchTextMax, text.c_str(), _TRUNCATE);
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_SIZE:
            if (wParam == SIZE_MINIMIZED) {
                KillTimer(window, kRefreshTimer);  // no work while nobody can see it
            } else {
                Layout();
                SetCoalescableTimer(window, kRefreshTimer, 1000, nullptr, 200);
                Refresh();
            }
            return 0;
        case WM_TIMER:
            Refresh();
            return 0;
        case WM_COMMAND:
            if (LOWORD(wParam) == kStartStop) StartOrStop();
            if (LOWORD(wParam) == kOpenLogs) ShellExecuteW(window, L"open", LogDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        case WM_NOTIFY: {
            auto* header = reinterpret_cast<NMHDR*>(lParam);
            if (header->idFrom == kList && header->code == LVN_GETDISPINFOW) {
                FillCell(reinterpret_cast<NMLVDISPINFOW*>(lParam)->item);
            } else if (header->idFrom == kList && header->code == LVN_ITEMCHANGED) {
                ShowDetails();
            }
            return 0;
        }
        case WM_GETMINMAXINFO:
            reinterpret_cast<MINMAXINFO*>(lParam)->ptMinTrackSize = {Scale(640), Scale(420)};
            return 0;
        case WM_DPICHANGED: {
            g_dpi = HIWORD(wParam);
            ApplyFont();
            SetColumnWidths();
            const RECT* to = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(window, nullptr, to->left, to->top, to->right - to->left, to->bottom - to->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_CTLCOLORSTATIC:
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(window, message, wParam, lParam);
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    // Only one window: opening the program again brings the existing one to the front.
    CreateMutexW(nullptr, FALSE, L"Local\\GameMonitor.Window");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(L"GameMonitorUI", nullptr)) {
            if (IsIconic(existing)) ShowWindowAsync(existing, SW_RESTORE);
            SetForegroundWindow(existing);
        }
        return 0;
    }

    const Config config = LoadConfig();
    LogOpen(config.logDir, L"ui.log");
    InstallCrashHandler(nullptr);
    const CpuPlacement cpus = PlaceProcessOnQuietCores();
    Log(LogLevel::Info, "ui", "window %s opened, %s", kVersion, cpus.description.c_str());

    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&controls);
    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hIcon = LoadAppIcon(ICON_APP, SM_CXICON);
    windowClass.hIconSm = LoadAppIcon(ICON_APP, SM_CXSMICON);
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    windowClass.lpszClassName = L"GameMonitorUI";
    RegisterClassExW(&windowClass);

    g_dpi = GetDpiForSystem();
    g_window = CreateWindowExW(0, windowClass.lpszClassName, Wide(Format("Game Monitor %s", kVersion)).c_str(), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                               CW_USEDEFAULT, CW_USEDEFAULT, Scale(960), Scale(620), nullptr, nullptr, instance, nullptr);
    if (!g_window) {
        Log(LogLevel::Error, "ui", "cannot create the window: %s", ErrorText(GetLastError()).c_str());
        return 1;
    }
    g_dpi = GetDpiForWindow(g_window);
    CreateControls(instance);
    ShowDetails();
    ShowWindow(g_window, show);

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(g_window, &message)) continue;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    Log(LogLevel::Info, "ui", "window closed");
    return 0;
}
