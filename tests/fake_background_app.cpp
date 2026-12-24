// Pretends to be a badly behaved background program: blocks one CPU core for a while.
//   FakeBackgroundApp.exe <cpu> <milliseconds>
#include <windows.h>
#include <cstdlib>

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    if (__argc < 3) return 1;
    const ULONGLONG duration = _wtoi(__wargv[2]);
    if (duration > 2000) return 1;  // it runs at high priority, so never for long
    SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << _wtoi(__wargv[1]));
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    LARGE_INTEGER frequency, start, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    do {
        QueryPerformanceCounter(&now);
    } while (static_cast<ULONGLONG>(now.QuadPart - start.QuadPart) * 1000 / frequency.QuadPart < duration);
    return 0;
}
