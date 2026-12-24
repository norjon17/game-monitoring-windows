// Icon ids, shared by the code and the resource files.
#pragma once
#define ICON_APP 1  // green; first, so Windows shows it for the exe file. Also: watching a game
#define ICON_WAITING 2
#define ICON_ERROR 3

#ifndef RC_INVOKED
#include <windows.h>

// Loads an icon at the size given by a system metric such as SM_CXSMICON. Caller owns the icon.
// Not LR_SHARED: that cache ignores the size and could return the large icon for a small one.
inline HICON LoadAppIcon(int id, int sizeMetric) {
    const int size = GetSystemMetrics(sizeMetric);
    return static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(id), IMAGE_ICON,
                                         size, size, LR_DEFAULTCOLOR));
}
#endif
