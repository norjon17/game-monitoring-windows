#include "trace_session.h"

#include <vector>

#include "../common/common.h"

namespace gm {

namespace {
struct Properties {
    EVENT_TRACE_PROPERTIES base{};
    wchar_t name[128]{};
    Properties() {
        base.Wnode.BufferSize = sizeof(Properties);
        base.LoggerNameOffset = offsetof(Properties, name);
    }
};
}  // namespace

ULONG TraceSession::StopByName(const wchar_t* name) {
    Properties properties;
    return ControlTraceW(0, name, &properties.base, EVENT_TRACE_CONTROL_STOP);
}

ULONG TraceSession::Start(const Options& options) {
    Stop();
    name_ = options.name;
    const std::string shortName = Utf8(name_);
    if (StopByName(options.name) == ERROR_SUCCESS) {
        Log(LogLevel::Warn, "trace", "%s was still running from an earlier crash, removed it",
            shortName.c_str());
    }

    Properties properties;
    EVENT_TRACE_PROPERTIES& p = properties.base;
    p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    p.Wnode.ClientContext = 1;  // timestamps from QueryPerformanceCounter
    p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    p.BufferSize = options.bufferKb;
    p.MinimumBuffers = options.minBuffers;
    p.MaximumBuffers = options.maxBuffers;
    p.FlushTimer = 1;
    if (options.kernelFlags) {
        p.LogFileMode |= EVENT_TRACE_SYSTEM_LOGGER_MODE;
        p.EnableFlags = options.kernelFlags;
    }
    const ULONG status = StartTraceW(&session_, options.name, &p);
    if (status != ERROR_SUCCESS) {
        session_ = 0;
        const char* hint = status == ERROR_ACCESS_DENIED        ? ". Run as administrator"
                           : status == ERROR_NO_SYSTEM_RESOURCES ? ". Too many tracing tools are running"
                                                                 : "";
        Log(LogLevel::Error, "trace", "%s could not start: %s%s", shortName.c_str(),
            ErrorText(status).c_str(), hint);
        return status;
    }
    Log(LogLevel::Info, "trace", "%s started (%lu-%lu buffers of %lu KB)", shortName.c_str(),
        p.MinimumBuffers, p.MaximumBuffers, p.BufferSize);
    return status;
}

ULONG TraceSession::Enable(const GUID& provider, ULONGLONG keyword,
                           std::initializer_list<USHORT> eventIds) {
    std::vector<BYTE> storage(sizeof(EVENT_FILTER_EVENT_ID) + sizeof(USHORT) * eventIds.size());
    auto* filter = reinterpret_cast<EVENT_FILTER_EVENT_ID*>(storage.data());
    filter->FilterIn = TRUE;
    filter->Count = static_cast<USHORT>(eventIds.size());
    USHORT* out = filter->Events;
    for (USHORT id : eventIds) *out++ = id;

    EVENT_FILTER_DESCRIPTOR descriptor{};
    descriptor.Ptr = reinterpret_cast<ULONGLONG>(filter);
    descriptor.Size = static_cast<ULONG>(sizeof(EVENT_FILTER_EVENT_ID) +
                                         sizeof(USHORT) * (eventIds.size() - ANYSIZE_ARRAY));
    descriptor.Type = EVENT_FILTER_TYPE_EVENT_ID;
    ENABLE_TRACE_PARAMETERS parameters{};
    parameters.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
    parameters.EnableFilterDesc = &descriptor;
    parameters.FilterDescCount = 1;
    return EnableTraceEx2(session_, &provider, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                          TRACE_LEVEL_INFORMATION, keyword, 0, 0, &parameters);
}

ULONG TraceSession::Read(PEVENT_RECORD_CALLBACK callback, void* context) {
    EVENT_TRACE_LOGFILEW log{};
    log.LoggerName = name_.data();
    log.ProcessTraceMode =
        PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    log.EventRecordCallback = callback;
    log.Context = context;
    reader_ = OpenTraceW(&log);
    if (reader_ == INVALID_PROCESSTRACE_HANDLE) {
        const ULONG error = GetLastError();
        Log(LogLevel::Error, "trace", "%s could not be read: %s", Utf8(name_).c_str(),
            ErrorText(error).c_str());
        return error;
    }
    readerEnded_ = false;
    thread_ = std::thread([this] {
        // Back to normal priority within our below-normal process: a full CPU is exactly when the
        // events matter, and falling behind would lose them.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        const ULONG status = ProcessTrace(&reader_, 1, nullptr, nullptr);
        readerEnded_ = true;
        Log(LogLevel::Info, "trace", "%s reader finished: %s", Utf8(name_).c_str(),
            ErrorText(status).c_str());
    });
    return ERROR_SUCCESS;
}

void TraceSession::Stop() {
    if (session_) {
        Properties properties;
        const ULONG status = ControlTraceW(session_, nullptr, &properties.base, EVENT_TRACE_CONTROL_STOP);
        if (status != ERROR_SUCCESS && status != ERROR_WMI_INSTANCE_NOT_FOUND) {
            Log(LogLevel::Warn, "trace", "%s did not stop cleanly: %s", Utf8(name_).c_str(),
                ErrorText(status).c_str());
        }
        session_ = 0;
    }
    if (reader_ != INVALID_PROCESSTRACE_HANDLE) CloseTrace(reader_);
    if (thread_.joinable()) thread_.join();
    reader_ = INVALID_PROCESSTRACE_HANDLE;
}

TraceSession::Stats TraceSession::Query() const {
    Stats stats;
    Properties properties;
    if (session_ && ControlTraceW(session_, nullptr, &properties.base, EVENT_TRACE_CONTROL_QUERY) ==
                        ERROR_SUCCESS) {
        stats.eventsLost = properties.base.EventsLost;
        stats.realTimeBuffersLost = properties.base.RealTimeBuffersLost;
        stats.buffers = properties.base.NumberOfBuffers;
        stats.bufferKb = properties.base.BufferSize;
    }
    return stats;
}

}  // namespace gm
