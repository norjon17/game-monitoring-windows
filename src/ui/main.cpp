// GameMonitorUI.exe: shows recorded stutters. Reads files only, so it can be closed at any time.
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

#include "../common/common.h"
#include "../icons/icons.h"

namespace {

using namespace gm;

enum Id : int { kStartStop = 100, kOpenLogs, kList, kDetails, kStatusText, kSearch, kCount, kGroupLabel, kGroupBy, kToggleGroups, kFindKey };
constexpr UINT_PTR kRefreshTimer = 1;
constexpr size_t kMaxRows = 2000;
enum Field { kTime, kGame, kKind, kFrameMs, kNormalMs, kFps, kCause, kCulprit, kConfidence, kSummary, kMore, kFieldCount };

enum Column { kColTime, kColGame, kColKind, kColLength, kColCause, kColCertainty, kColumnCount };
constexpr const wchar_t* kTitles[kColumnCount] = {L"Time", L"Game", L"What", L"Length", L"Most likely cause", L"Certainty"};
enum GroupBy { kByCause, kByGame, kByKind, kNoGroups };
constexpr const wchar_t* kGroupNames[] = {L"Program / cause", L"Game", L"What happened", L"Nothing (one list)"};

struct Row {
    std::vector<std::wstring> fields;
    uint32_t id = 0;  // stays the same while the list is sorted or filtered
    double length = 0, certainty = 0;
};

HWND g_window, g_status, g_startStop, g_openLogs, g_search, g_count, g_groupLabel, g_groupBy, g_toggleGroups, g_list, g_details;
HFONT g_font;
UINT g_dpi = 96;
std::vector<Row> g_rows;  // oldest first, ids without gaps
uint32_t g_nextId = 0;
std::vector<uint32_t> g_shown;  // ids in the order of the list
int g_sortColumn = kColTime;
bool g_sortDescending = true;
GroupBy g_grouping = kByCause;
std::vector<std::wstring> g_groups;    // index = group id in the list
std::set<std::wstring> g_collapsed;    // groups the user closed
bool g_rebuilding = false;
std::string g_partialLine;
LONGLONG g_readUpTo = 0;
bool g_running = false;
uint64_t g_startClickedAt = 0;

int Scale(int value) { return MulDiv(value, static_cast<int>(g_dpi), 96); }

const wchar_t* ConfidenceWord(double confidence) {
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
    row.id = g_nextId++;
    row.length = _wtof(row.fields[kFrameMs].c_str());
    row.certainty = _wtof(row.fields[kConfidence].c_str());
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

const Row* RowOfId(uint32_t id) {
    const size_t index = g_rows.empty() ? 0 : id - g_rows.front().id;
    return index < g_rows.size() ? &g_rows[index] : nullptr;
}

const Row* RowAt(int listIndex) {
    return listIndex >= 0 && listIndex < static_cast<int>(g_shown.size()) ? RowOfId(g_shown[listIndex]) : nullptr;
}

const Row* SelectedRow() { return RowAt(ListView_GetNextItem(g_list, -1, LVNI_SELECTED)); }

// "game (loading data)" -> "The game: loading data"
std::wstring CauseLabel(const std::wstring& culprit) {
    if (culprit == L"game") return L"The game itself";
    if (culprit == L"unknown") return L"Not clear";
    if (culprit.starts_with(L"game (") && culprit.back() == L')') return L"The game: " + culprit.substr(6, culprit.size() - 7);
    return culprit;
}

std::wstring CellText(const Row& row, int column) {
    const auto& f = row.fields;
    switch (column) {
        case kColTime: return f[kTime].substr(0, 19);
        case kColGame: return f[kGame];
        case kColKind: return f[kKind];
        case kColLength: return f[kKind] == L"FPS drop" ? f[kFps] + L" FPS" : f[kFrameMs] + L" ms";
        case kColCause: return CauseLabel(f[kCulprit]);
        case kColCertainty: return ConfidenceWord(row.certainty);
        default: return {};
    }
}

std::wstring GroupOf(const Row& row) {
    return CellText(row, g_grouping == kByCause ? kColCause : g_grouping == kByGame ? kColGame : kColKind);
}

// True if every word of the search is somewhere in the row or its details.
bool Matches(const Row& row, const std::vector<std::wstring>& words) {
    if (words.empty()) return true;
    std::wstring text;
    for (int column = 0; column < kColumnCount; ++column) text += CellText(row, column) + L'\n';
    text += row.fields[kSummary] + L'\n' + row.fields[kMore];
    return std::all_of(words.begin(), words.end(), [&](const std::wstring& word) {
        return FindStringOrdinal(FIND_FROMSTART, text.c_str(), static_cast<int>(text.size()), word.c_str(),
                                 static_cast<int>(word.size()), TRUE) >= 0;
    });
}

bool SortsBefore(const Row& a, const Row& b) {
    int order = 0;
    if (g_sortColumn == kColLength) order = a.length < b.length ? -1 : a.length > b.length;
    else if (g_sortColumn == kColCertainty) order = a.certainty < b.certainty ? -1 : a.certainty > b.certainty;
    else if (g_sortColumn != kColTime) order = lstrcmpiW(CellText(a, g_sortColumn).c_str(), CellText(b, g_sortColumn).c_str());
    if (g_sortColumn == kColTime) return g_sortDescending ? a.id > b.id : a.id < b.id;
    if (order == 0) return a.id > b.id;  // newest first among equals
    return g_sortDescending ? order > 0 : order < 0;
}

// ---- Display ---------------------------------------------------------------

void ShowDetails() {
    std::wstring text;
    if (const Row* row = SelectedRow()) {
        const auto& f = row->fields;
        text = f[kKind] + L" in " + f[kGame] + L" at " + f[kTime] + L"\r\nThis frame took " + f[kFrameMs] +
               L" ms. Normal is " + f[kNormalMs] + L" ms.\r\n\r\nMost likely cause: " + CauseLabel(f[kCulprit]) + L"\r\n" +
               f[kSummary] + L".\r\nCertainty: " + ConfidenceWord(row->certainty) + L"\r\n\r\n";
        std::wstring more = f[kMore];
        for (size_t at; (at = more.find(L" | ")) != std::wstring::npos;) more.replace(at, 3, L"\r\n");
        text += more;
    } else if (g_rows.empty()) {
        text = L"No stutters recorded yet.\r\n\r\n1. Click Start monitoring and accept the Windows prompt.\r\n"
               L"2. Play your game. You can close this window.\r\n3. Come back here after a stutter.";
    } else if (g_shown.empty()) {
        text = L"No stutter matches this search.\r\n\r\nThe search also looks inside the details. Press Esc to clear it.";
    } else {
        std::map<std::wstring, int> counts;
        for (const uint32_t id : g_shown) {
            if (const Row* r = RowOfId(id)) ++counts[CauseLabel(r->fields[kCulprit]) + L"  (" + r->fields[kGame] + L")"];
        }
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

void ShowSortArrow() {
    const HWND header = ListView_GetHeader(g_list);
    for (int i = 0; i < kColumnCount; ++i) {
        HDITEMW item{HDI_FORMAT};
        Header_GetItem(header, i, &item);
        item.fmt &= ~(HDF_SORTUP | HDF_SORTDOWN);
        if (i == g_sortColumn) item.fmt |= g_sortDescending ? HDF_SORTDOWN : HDF_SORTUP;
        Header_SetItem(header, i, &item);
    }
}

void RememberCollapsedGroups() {
    for (int i = 0; i < static_cast<int>(g_groups.size()); ++i) {
        if (ListView_GetGroupState(g_list, i, LVGS_COLLAPSED)) g_collapsed.insert(g_groups[i]);
        else g_collapsed.erase(g_groups[i]);
    }
}

// The group with the most stutters comes first.
void AddGroups(std::map<std::wstring, int>& groupIds) {
    struct Total { int count = 0; double longest = 0; };
    std::map<std::wstring, Total> totals;
    for (const uint32_t id : g_shown) {
        const Row& row = *RowOfId(id);
        Total& total = totals[GroupOf(row)];
        ++total.count;
        if (row.fields[kKind] != L"FPS drop") total.longest = (std::max)(total.longest, row.length);
    }
    std::vector<std::pair<std::wstring, Total>> sorted(totals.begin(), totals.end());
    std::stable_sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
    for (const auto& [name, total] : sorted) {
        std::wstring header = name + L"  -  " + std::to_wstring(total.count) + (total.count == 1 ? L" time" : L" times");
        if (total.longest > 0) header += L", longest " + std::to_wstring(std::lround(total.longest)) + L" ms";
        LVGROUP group{sizeof(group)};
        group.mask = LVGF_HEADER | LVGF_GROUPID | LVGF_STATE;
        group.pszHeader = header.data();
        group.iGroupId = static_cast<int>(g_groups.size());
        group.stateMask = LVGS_COLLAPSIBLE | LVGS_COLLAPSED;
        group.state = LVGS_COLLAPSIBLE | (g_collapsed.contains(name) ? LVGS_COLLAPSED : 0);
        ListView_InsertGroup(g_list, -1, &group);
        groupIds[name] = group.iGroupId;
        g_groups.push_back(name);
    }
}

// Fills the list again after new rows or another search, sorting or grouping.
// Keeps the selected stutter, the closed groups and, if asked, the scroll position.
void RebuildList(bool keepScroll) {
    const Row* selectedRow = SelectedRow();
    const uint32_t selected = selectedRow ? selectedRow->id : UINT32_MAX;
    const int scroll = keepScroll ? GetScrollPos(g_list, SB_VERT) : 0;
    RememberCollapsedGroups();

    std::vector<std::wstring> words;
    std::wstring search(static_cast<size_t>(GetWindowTextLengthW(g_search)) + 1, L'\0');
    search.resize(GetWindowTextW(g_search, search.data(), static_cast<int>(search.size())));
    for (size_t at = 0; (at = search.find_first_not_of(L' ', at)) != std::wstring::npos;) {
        const size_t end = (std::min)(search.find(L' ', at), search.size());
        words.push_back(search.substr(at, end - at));
        at = end;
    }

    g_rebuilding = true;
    SetWindowRedraw(g_list, FALSE);
    ListView_DeleteAllItems(g_list);
    ListView_RemoveAllGroups(g_list);
    g_groups.clear();
    g_shown.clear();
    for (const Row& row : g_rows) {
        if (Matches(row, words)) g_shown.push_back(row.id);
    }
    std::sort(g_shown.begin(), g_shown.end(), [](uint32_t a, uint32_t b) { return SortsBefore(*RowOfId(a), *RowOfId(b)); });

    std::map<std::wstring, int> groupIds;
    ListView_EnableGroupView(g_list, g_grouping != kNoGroups);
    if (g_grouping != kNoGroups) AddGroups(groupIds);
    ListView_SetItemCount(g_list, static_cast<int>(g_shown.size()));
    int selectedIndex = -1;
    for (int i = 0; i < static_cast<int>(g_shown.size()); ++i) {
        LVITEMW item{LVIF_TEXT};
        item.iItem = i;
        item.pszText = LPSTR_TEXTCALLBACKW;
        if (g_grouping != kNoGroups) {
            item.mask |= LVIF_GROUPID;
            item.iGroupId = groupIds[GroupOf(*RowOfId(g_shown[i]))];
        }
        ListView_InsertItem(g_list, &item);
        for (int column = 1; column < kColumnCount; ++column) ListView_SetItemText(g_list, i, column, LPSTR_TEXTCALLBACKW);
        if (g_shown[i] == selected) selectedIndex = i;
    }
    if (selectedIndex >= 0) {
        ListView_SetItemState(g_list, selectedIndex, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    SetWindowRedraw(g_list, TRUE);
    if (scroll > 0) {
        // Grouped lists scroll by pixel, others by row.
        RECT line{};
        ListView_GetItemRect(g_list, 0, &line, LVIR_BOUNDS);
        ListView_Scroll(g_list, 0, g_grouping != kNoGroups ? scroll : scroll * (line.bottom - line.top));
    } else if (!keepScroll && selectedIndex >= 0) {
        ListView_EnsureVisible(g_list, selectedIndex, FALSE);
    }
    RedrawWindow(g_list, nullptr, nullptr, RDW_ERASE | RDW_FRAME | RDW_INVALIDATE | RDW_ALLCHILDREN);
    g_rebuilding = false;

    std::wstring count = std::to_wstring(g_shown.size());
    if (!words.empty()) count += L" of " + std::to_wstring(g_rows.size());
    SetWindowTextW(g_count, (count + (g_shown.size() == 1 && words.empty() ? L" stutter" : L" stutters")).c_str());
    ShowDetails();
}

// Closes every group for an overview, or opens them all if they are closed already.
void ToggleGroups() {
    RememberCollapsedGroups();
    const bool close = std::any_of(g_groups.begin(), g_groups.end(), [](const auto& name) { return !g_collapsed.contains(name); });
    for (int i = 0; i < static_cast<int>(g_groups.size()); ++i) {
        ListView_SetGroupState(g_list, i, LVGS_COLLAPSED, close ? LVGS_COLLAPSED : 0);
    }
}

void SortBy(int column) {
    if (column == g_sortColumn) {
        g_sortDescending = !g_sortDescending;
    } else {
        g_sortColumn = column;  // newest, longest and most certain first, names from A to Z
        g_sortDescending = column == kColTime || column == kColLength || column == kColCertainty;
    }
    ShowSortArrow();
    RebuildList(false);
}

void Refresh() {
    ShowStatus();
    if (ReadNewRows()) RebuildList(true);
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
    const int tools = gap + buttonHeight + gap, toolHeight = Scale(24), textTop = tools + Scale(4);
    const int comboWidth = Scale(160), labelWidth = Scale(62), countWidth = Scale(120), toggleWidth = Scale(110);
    const int groupLeft = area.right - gap - toggleWidth - gap - comboWidth;
    const int searchWidth = (std::min)(Scale(360), groupLeft - labelWidth - countWidth - 3 * gap);
    const int top = tools + toolHeight + gap;
    const int detailsHeight = (std::max)(Scale(120), static_cast<int>(area.bottom) * 38 / 100);
    const int listHeight = (std::max)(Scale(80), static_cast<int>(area.bottom) - top - detailsHeight - 2 * gap);
    MoveWindow(g_status, gap, gap + Scale(5), (std::max)(0, width - 2 * buttonWidth - 2 * gap), buttonHeight - Scale(5), TRUE);
    MoveWindow(g_startStop, area.right - gap - buttonWidth, gap, buttonWidth, buttonHeight, TRUE);
    MoveWindow(g_openLogs, area.right - 2 * (gap + buttonWidth), gap, buttonWidth, buttonHeight, TRUE);
    MoveWindow(g_search, gap, tools, searchWidth, toolHeight, TRUE);
    MoveWindow(g_count, gap + searchWidth + gap, textTop, countWidth, toolHeight - Scale(4), TRUE);
    MoveWindow(g_groupLabel, groupLeft - labelWidth, textTop, labelWidth, toolHeight - Scale(4), TRUE);
    MoveWindow(g_groupBy, groupLeft, tools, comboWidth, Scale(200), TRUE);
    MoveWindow(g_toggleGroups, area.right - gap - toggleWidth, tools, toggleWidth, toolHeight, TRUE);
    MoveWindow(g_list, gap, top, width, listHeight, TRUE);
    MoveWindow(g_details, gap, top + listHeight + gap, width, detailsHeight, TRUE);
}

void ApplyFont() {
    NONCLIENTMETRICSW metrics{sizeof(metrics)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, g_dpi);
    const HFONT old = g_font;
    g_font = CreateFontIndirectW(&metrics.lfMessageFont);
    for (HWND child : {g_status, g_startStop, g_openLogs, g_search, g_count, g_groupLabel, g_groupBy, g_toggleGroups, g_list, g_details}) {
        SetWindowFont(child, g_font, TRUE);
    }
    if (old) DeleteObject(old);
}

void SetColumnWidths() {
    static constexpr int kWidths[kColumnCount] = {140, 230, 90, 80, 280, 80};
    for (int i = 0; i < kColumnCount; ++i) ListView_SetColumnWidth(g_list, i, Scale(kWidths[i]));
}

void CreateControls(HINSTANCE instance) {
    const auto create = [&](const wchar_t* type, const wchar_t* text, DWORD style, DWORD exStyle, int id) {
        return CreateWindowExW(exStyle, type, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g_window,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
    };
    g_status = create(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX, 0, kStatusText);
    g_openLogs = create(L"BUTTON", L"Open logs folder", WS_TABSTOP, 0, kOpenLogs);
    g_startStop = create(L"BUTTON", L"Start monitoring", WS_TABSTOP, 0, kStartStop);
    g_search = create(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, kSearch);
    Edit_SetCueBannerTextFocused(g_search, L"Search program, driver, game, date... (Ctrl+F)", TRUE);
    Edit_LimitText(g_search, 200);
    g_count = create(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 0, kCount);
    g_groupLabel = create(L"STATIC", L"Group by", SS_LEFT, 0, kGroupLabel);
    g_groupBy = create(WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 0, kGroupBy);
    for (const wchar_t* name : kGroupNames) ComboBox_AddString(g_groupBy, name);
    ComboBox_SetCurSel(g_groupBy, g_grouping);
    g_toggleGroups = create(L"BUTTON", L"Open / close all", WS_TABSTOP, 0, kToggleGroups);
    g_list = create(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                    WS_EX_CLIENTEDGE, kList);
    g_details = create(L"EDIT", L"", WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                       WS_EX_CLIENTEDGE, kDetails);
    ListView_SetExtendedListViewStyle(g_list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    for (int i = 0; i < kColumnCount; ++i) {
        LVCOLUMNW column{LVCF_TEXT | LVCF_FMT, i == kColLength ? LVCFMT_RIGHT : LVCFMT_LEFT};
        column.pszText = const_cast<wchar_t*>(kTitles[i]);
        ListView_InsertColumn(g_list, i, &column);
    }
    ShowSortArrow();
    ApplyFont();
    SetColumnWidths();
}

void FillCell(LVITEMW& item) {
    if (!(item.mask & LVIF_TEXT) || item.cchTextMax <= 0) return;
    const Row* row = RowAt(item.iItem);
    wcsncpy_s(item.pszText, item.cchTextMax, row ? CellText(*row, item.iSubItem).c_str() : L"", _TRUNCATE);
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
            if (LOWORD(wParam) == kSearch && HIWORD(wParam) == EN_CHANGE) RebuildList(false);
            if (LOWORD(wParam) == kToggleGroups) ToggleGroups();
            if (LOWORD(wParam) == kFindKey) {
                SetFocus(g_search);
                Edit_SetSel(g_search, 0, -1);
            }
            if (LOWORD(wParam) == IDCANCEL && GetWindowTextLengthW(g_search)) SetWindowTextW(g_search, L"");  // Esc
            if (LOWORD(wParam) == kGroupBy && HIWORD(wParam) == CBN_SELCHANGE) {
                RememberCollapsedGroups();
                g_grouping = static_cast<GroupBy>(ComboBox_GetCurSel(g_groupBy));
                EnableWindow(g_toggleGroups, g_grouping != kNoGroups);
                RebuildList(false);
            }
            if (LOWORD(wParam) == kOpenLogs) ShellExecuteW(window, L"open", LogDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        case WM_NOTIFY: {
            auto* header = reinterpret_cast<NMHDR*>(lParam);
            if (header->idFrom == kList && header->code == LVN_GETDISPINFOW) {
                FillCell(reinterpret_cast<NMLVDISPINFOW*>(lParam)->item);
            } else if (header->idFrom == kList && header->code == LVN_ITEMCHANGED) {
                if (!g_rebuilding) ShowDetails();
            } else if (header->idFrom == kList && header->code == LVN_COLUMNCLICK) {
                SortBy(reinterpret_cast<NMLISTVIEW*>(lParam)->iSubItem);
            }
            return 0;
        }
        case WM_GETMINMAXINFO:
            reinterpret_cast<MINMAXINFO*>(lParam)->ptMinTrackSize = {Scale(700), Scale(420)};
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
    RebuildList(false);
    ShowWindow(g_window, show);

    ACCEL findKey{FVIRTKEY | FCONTROL, 'F', kFindKey};
    const HACCEL keys = CreateAcceleratorTableW(&findKey, 1);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (TranslateAcceleratorW(g_window, keys, &message) || IsDialogMessageW(g_window, &message)) continue;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    Log(LogLevel::Info, "ui", "window closed");
    return 0;
}
