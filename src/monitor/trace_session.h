// Thin wrapper around one real-time ETW session and the thread that reads it.
#pragma once
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>

#include <atomic>
#include <initializer_list>
#include <string>
#include <thread>

namespace gm {

class TraceSession {
public:
    struct Options {
        const wchar_t* name;
        ULONG kernelFlags = 0;  // non-zero makes this a kernel ("system") session
        ULONG bufferKb = 16;
        ULONG minBuffers = 0;
        ULONG maxBuffers = 0;
    };
    struct Stats {
        ULONG eventsLost = 0;
        ULONG realTimeBuffersLost = 0;
        ULONG buffers = 0;
        ULONG bufferKb = 0;
    };

    ~TraceSession() { Stop(); }

    // Removes a session of the same name left behind by a crash, then starts a new one.
    ULONG Start(const Options& options);
    // Asks Windows to send only the listed event ids from a provider.
    ULONG Enable(const GUID& provider, ULONGLONG keyword, std::initializer_list<USHORT> eventIds);
    ULONG Read(PEVENT_RECORD_CALLBACK callback, void* context);
    void Stop();

    bool Running() const { return session_ != 0; }
    // True if the reading thread ended although nobody called Stop().
    bool EndedUnexpectedly() const { return readerEnded_ && Running(); }
    Stats Query() const;

    static ULONG StopByName(const wchar_t* name);

private:
    std::wstring name_;
    TRACEHANDLE session_ = 0;
    TRACEHANDLE reader_ = INVALID_PROCESSTRACE_HANDLE;
    std::thread thread_;
    std::atomic<bool> readerEnded_{false};
};

}  // namespace gm
