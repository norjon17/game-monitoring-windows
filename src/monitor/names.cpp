#include "names.h"

#include "../common/common.h"

#include <psapi.h>
#include <winsvc.h>

#include <algorithm>

namespace gm {

size_t NameTable::LoadDrivers() {
    drivers_.clear();
    DWORD bytes = 0;
    EnumDeviceDrivers(nullptr, 0, &bytes);
    std::vector<void*> bases(bytes / sizeof(void*) + 32);
    if (!EnumDeviceDrivers(bases.data(), static_cast<DWORD>(bases.size() * sizeof(void*)), &bytes)) {
        return 0;
    }
    bases.resize((std::min)(bases.size(), static_cast<size_t>(bytes / sizeof(void*))));
    for (void* base : bases) {
        wchar_t name[MAX_PATH];
        // Without the right privilege Windows reports every address as zero.
        if (base && GetDeviceDriverBaseNameW(base, name, MAX_PATH)) {
            drivers_.push_back({reinterpret_cast<uint64_t>(base), Utf8(name)});
        }
    }
    std::sort(drivers_.begin(), drivers_.end(),
              [](const Driver& l, const Driver& r) { return l.base < r.base; });
    return drivers_.size();
}

std::string NameTable::ProcessName(uint32_t pid) const {
    const auto found = processes_.find(pid);
    if (found != processes_.end() && !found->second.empty()) return found->second;
    const std::string name = ExeNameOf(pid);
    return name.empty() ? Format("process %u", pid) : name;
}

std::string NameTable::DriverAt(uint64_t address) const {
    const auto next = std::upper_bound(drivers_.begin(), drivers_.end(), address,
                                       [](uint64_t a, const Driver& d) { return a < d.base; });
    if (next == drivers_.begin()) return "unknown driver";
    // Drivers are at most a few hundred MB; further away means it was loaded after our list was read.
    const Driver& driver = *(next - 1);
    return address - driver.base < 0x20000000 ? driver.name : "unknown driver";
}

static std::wstring PathOf(uint32_t pid) {
    std::wstring path(1024, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return {};
    const BOOL ok = QueryFullProcessImageNameW(process, 0, path.data(), &size);
    CloseHandle(process);
    path.resize(ok ? size : 0);
    return path;
}

std::string ExeNameOf(uint32_t pid) {
    const std::wstring path = PathOf(pid);
    return Utf8(path.substr(path.find_last_of(L'\\') + 1));
}

static std::string ServicesIn(uint32_t pid) {
    SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ENUMERATE_SERVICE);
    if (!manager) return {};
    DWORD bytes = 0, count = 0, resume = 0;
    EnumServicesStatusExW(manager, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_ACTIVE, nullptr, 0,
                          &bytes, &count, &resume, nullptr);
    std::vector<BYTE> buffer(bytes + 4096);
    std::string text;
    int listed = 0;
    if (EnumServicesStatusExW(manager, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_ACTIVE,
                              buffer.data(), static_cast<DWORD>(buffer.size()), &bytes, &count, &resume,
                              nullptr)) {
        const auto* services = reinterpret_cast<const ENUM_SERVICE_STATUS_PROCESSW*>(buffer.data());
        for (DWORD i = 0; i < count && listed < 3; ++i) {
            if (services[i].ServiceStatusProcess.dwProcessId == pid) {
                text += (text.empty() ? "" : ", ") + Utf8(services[i].lpDisplayName);
                ++listed;
            }
        }
    }
    CloseServiceHandle(manager);
    return text;
}

static std::string FileDescription(const std::wstring& path) {
    DWORD ignored;
    const DWORD size = path.empty() ? 0 : GetFileVersionInfoSizeW(path.c_str(), &ignored);
    std::vector<BYTE> data(size);
    if (!size || !GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return {};
    struct { WORD language, codePage; } *translation;
    UINT length;
    if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation",
                        reinterpret_cast<void**>(&translation), &length) ||
        length < sizeof(*translation)) {
        return {};
    }
    wchar_t key[64];
    swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\FileDescription", translation->language,
               translation->codePage);
    wchar_t* text;
    if (!VerQueryValueW(data.data(), key, reinterpret_cast<void**>(&text), &length) || length < 2) {
        return {};
    }
    return Utf8(text);
}

std::string DescribeProcess(uint32_t pid, const std::string& name) {
    std::string extra;
    if (ToLower(name) == "svchost.exe") extra = ServicesIn(pid);
    if (extra.empty()) extra = FileDescription(PathOf(pid));
    std::replace(extra.begin(), extra.end(), '\t', ' ');
    if (extra.empty() || ToLower(extra) == ToLower(name)) return name;
    return name + " (" + extra + ")";
}

std::string DescribeDriver(const std::string& name) {
    static constexpr struct { const char *file, *meaning; } kKnown[] = {
        {"nvlddmkm.sys", "NVIDIA graphics driver"}, {"amdkmdag.sys", "AMD graphics driver"},
        {"igdkmd", "Intel graphics driver"},
        {"dxgkrnl.sys", "Windows graphics"},        {"dxgmms2.sys", "Windows graphics memory"},
        {"ndis.sys", "network"},                    {"tcpip.sys", "network"},
        {"netio.sys", "network"},                   {"rt640x64.sys", "Realtek network driver"},
        {"rtwlane", "Realtek Wi-Fi driver"},        {"netwtw", "Intel Wi-Fi driver"},
        {"storport.sys", "disk"},                   {"stornvme.sys", "NVMe disk"},
        {"iastor", "Intel storage driver"},         {"usbport.sys", "USB"},
        {"usbxhci.sys", "USB"},                     {"hdaudbus.sys", "audio"},
        {"portcls.sys", "audio"},                   {"nvhda64v.sys", "NVIDIA HDMI audio"},
        {"acpi.sys", "power management"},           {"wdf01000.sys", "device driver framework"},
        {"ntoskrnl.exe", "Windows kernel"},         {"hal.dll", "Windows kernel"},
        {"intelppm.sys", "CPU power management"},   {"wdfilter.sys", "Windows Defender"},
    };
    const std::string lower = ToLower(name);
    for (const auto& known : kKnown) {
        if (lower.starts_with(known.file)) return name + " (" + known.meaning + ")";
    }
    return name;
}

}  // namespace gm
