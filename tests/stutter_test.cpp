// A fake game: draws a plain screen at 100 FPS and stutters on purpose at known times.
// Writes what it did to stutter-test.tsv so run-test.ps1 can compare it with the monitor's results.
//   StutterTest.exe <log folder> [--window]    --window: small window instead of the whole screen
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include <cstdlib>
#include <cwchar>
#include <algorithm>
#include <thread>

#include "../src/common/common.h"

namespace {

using namespace gm;

constexpr int kDrawCpu = 2;  // the fake background program blocks this same core
constexpr double kFrameMs = 10;

enum class Action { Busy, Sleep, Hog, LowFps, End };
struct Step {
    double atSecond;
    Action action;
    int ms;
    const char* expected;  // regular expression for "cause culprit" in stutters.tsv
};
constexpr Step kSteps[] = {
    {9, Action::Busy, 150, "GameCpu game"},
    {12, Action::Sleep, 200, "Unknown unknown"},
    {15, Action::Hog, 150, "OtherProgramCpu FakeBackgroundApp"},
    {18, Action::Hog, 150, "OtherProgramCpu FakeBackgroundApp"},
    {21, Action::LowFps, 3000, ".*"},
    {27, Action::Hog, 600, "OtherProgramCpu FakeBackgroundApp"},
    {30, Action::End, 0, ""},
};

bool g_quit = false;

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_DESTROY || (message == WM_KEYDOWN && wParam == VK_ESCAPE)) {
        g_quit = true;
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void StartHog(int ms) {
    std::thread([ms] {  // starting a program takes a while: not on the drawing thread
        const std::wstring exe = ExeDir() + L"\\FakeBackgroundApp.exe";
        std::wstring command = L"\"" + exe + L"\" " + std::to_wstring(kDrawCpu) + L" " + std::to_wstring(ms);
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION process{};
        if (CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
        } else {
            Log(LogLevel::Error, "test", "cannot start FakeBackgroundApp: %s", ErrorText(GetLastError()).c_str());
        }
    }).detach();
}

int Fail(const char* what, HRESULT result) {
    Log(LogLevel::Error, "test", "%s failed: 0x%08lX", what, static_cast<unsigned long>(result));
    return 1;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    if (__argc < 2) return 2;
    LogOpen(__wargv[1], L"stutter-test.log");
    const bool windowed = __argc > 2 && wcscmp(__wargv[2], L"--window") == 0;
    const Step* step = kSteps;

    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = L"StutterTest";
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&windowClass);
    const int width = windowed ? 320 : GetSystemMetrics(SM_CXSCREEN);
    const int height = windowed ? 180 : GetSystemMetrics(SM_CYSCREEN);
    HWND window = CreateWindowExW(0, L"StutterTest", L"Stutter test (Esc to quit)", WS_POPUP | WS_VISIBLE, 0, 0,
                                  width, height, nullptr, nullptr, instance, nullptr);
    SetForegroundWindow(window);

    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 3;
    desc.OutputWindow = window;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain* swapChain = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    HRESULT result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                   D3D11_SDK_VERSION, &desc, &swapChain, &device, nullptr, &context);
    if (FAILED(result)) return Fail("D3D11CreateDeviceAndSwapChain", result);
    ID3D11Texture2D* buffer = nullptr;
    ID3D11RenderTargetView* target = nullptr;
    result = swapChain->GetBuffer(0, IID_PPV_ARGS(&buffer));
    if (SUCCEEDED(result)) result = device->CreateRenderTargetView(buffer, nullptr, &target);
    if (FAILED(result)) return Fail("CreateRenderTargetView", result);

    SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << kDrawCpu);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    Log(LogLevel::Info, "test", "started, pid %lu, %dx%d", GetCurrentProcessId(), width, height);

    const uint64_t start = QpcNow();
    uint64_t nextFrame = start;
    double slowUntil = 0;
    int frames = 0;
    double worstMs = 0;
    uint64_t lastFrame = start;
    while (!g_quit) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);

        const double second = QpcToMs(QpcNow() - start) / 1000;
        if (second >= step->atSecond) {
            if (step->action == Action::End) break;
            static constexpr const char* kNames[] = {"busy", "sleep", "hog", "low fps"};
            AppendLine(L"stutter-test.tsv", "time\taction\tms\texpected",
                       Format("%s\t%s\t%d\t%s", LocalTimeNow().c_str(), kNames[static_cast<int>(step->action)],
                              step->ms, step->expected));
            if (step->action == Action::Busy) {
                for (const uint64_t from = QpcNow(); QpcToMs(QpcNow() - from) < step->ms;) {}
            } else if (step->action == Action::Sleep) {
                Sleep(static_cast<DWORD>(step->ms));
            } else if (step->action == Action::Hog) {
                StartHog(step->ms);
            } else {
                slowUntil = second + step->ms / 1000.0;
            }
            ++step;
        }

        const float glow = 0.08f + 0.04f * static_cast<float>(frames % 200 < 100 ? frames % 100 : 100 - frames % 100) / 100;
        const float color[] = {0.02f, glow, glow * 1.6f, 1};
        context->OMSetRenderTargets(1, &target, nullptr);
        context->ClearRenderTargetView(target, color);
        swapChain->Present(0, 0);
        ++frames;
        const uint64_t now = QpcNow();
        worstMs = (std::max)(worstMs, QpcToMs(now - lastFrame));
        lastFrame = now;

        const uint64_t ticksPerMs = QpcFrequency() / 1000;
        nextFrame += static_cast<uint64_t>((second < slowUntil ? 33.0 : kFrameMs) * static_cast<double>(ticksPerMs));
        if (nextFrame < now) nextFrame = now;
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(QpcToMs(nextFrame - now) * 10000);
        if (due.QuadPart < 0 && timer) {
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 100);
        }
    }
    const double seconds = QpcToMs(QpcNow() - start) / 1000;
    Log(LogLevel::Info, "test", "finished%s: %.1f s, %d frames, %.0f FPS, longest frame %.0f ms",
        g_quit ? " early by the user" : "", seconds, frames, frames / seconds, worstMs);
    return g_quit ? 3 : 0;
}
