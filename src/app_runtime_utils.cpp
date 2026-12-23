#include "app_runtime_utils.hpp"

#include "types.hpp"

#include <roapi.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace hd2 {

namespace {

wchar_t g_crash_log_path[MAX_PATH]{};
std::atomic<bool> g_crash_log_enabled{false};

LONG WINAPI UnhandledCrashFilter(EXCEPTION_POINTERS* ep) {
    if (g_crash_log_enabled.load(std::memory_order_acquire) && g_crash_log_path[0] != L'\0') {
        HANDLE h = ::CreateFileW(g_crash_log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            SYSTEMTIME st{};
            ::GetLocalTime(&st);
            const DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0u;
            const void* addr = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionAddress : nullptr;
            char line[192];
            const int n = std::snprintf(
                line, sizeof(line),
                "[%04u-%02u-%02u %02u:%02u:%02u.%03u] FATAL unhandled exception code=0x%08lX addr=%p\r\n",
                st.wYear, st.wMonth, st.wDay,
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                static_cast<unsigned long>(code),
                addr);
            if (n > 0) {
                DWORD written = 0;
                ::WriteFile(h, line, static_cast<DWORD>(n), &written, nullptr);
            }
            ::CloseHandle(h);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

void DisableBackgroundTimerThrottling() {
    // Opt out of Windows 11 background timer-resolution throttling & EcoQoS so
    // macro key timings and the open-wheel tick stay crisp while Helldivers 2 is foreground.
    constexpr ULONG kControlExecutionSpeed = 0x1;
    constexpr ULONG kControlIgnoreTimerRes = 0x4;
    PROCESS_POWER_THROTTLING_STATE pts{};
    pts.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    pts.ControlMask = kControlExecutionSpeed | kControlIgnoreTimerRes;
    pts.StateMask = 0;
    ::SetProcessInformation(::GetCurrentProcess(), ProcessPowerThrottling, &pts, sizeof(pts));
}

ComScope::ComScope() {
    hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
}

ComScope::~ComScope() {
    if (SUCCEEDED(hr)) ::CoUninitialize();
}

RoMtaScope::RoMtaScope() {
    hr = ::RoInitialize(RO_INIT_MULTITHREADED);
}

RoMtaScope::~RoMtaScope() {
    if (SUCCEEDED(hr)) ::RoUninitialize();
}

HANDLE CreateHudHighResWaitTimer() {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    constexpr DWORD kHighResFlag = 0x00000002;
#else
    constexpr DWORD kHighResFlag = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif
    HANDLE h = ::CreateWaitableTimerExW(nullptr, nullptr, kHighResFlag, TIMER_ALL_ACCESS);
    if (!h) {
        h = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    return h;
}

std::filesystem::path ResolveBaseDir() {
    wchar_t buf[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::filesystem::path exe_dir = std::filesystem::path(buf).parent_path();
    // Support running directly from build/ during development as well as packaged root folder.
    if (std::filesystem::exists(exe_dir / L"ui" / L"index.html")) return exe_dir;
    if (std::filesystem::exists(exe_dir.parent_path() / L"ui" / L"index.html")) return exe_dir.parent_path();
    return exe_dir;
}

std::string TimeStampHms() {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

std::string TimeStampFullMs() {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return std::string(buf);
}

std::string TimeStampFileCompact() {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u%02u%02u_%02u%02u%02u_%03u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return std::string(buf);
}

bool CopyUtf8ToClipboard(HWND owner, const std::string& utf8) {
    const std::wstring w = Utf8ToWide(utf8);
    if (w.empty()) return false;
    if (!::OpenClipboard(owner)) return false;
    bool ok = false;
    if (::EmptyClipboard()) {
        const size_t bytes = (w.size() + 1u) * sizeof(wchar_t);
        HGLOBAL hmem = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (hmem) {
            void* dst = ::GlobalLock(hmem);
            if (dst) {
                std::memcpy(dst, w.c_str(), bytes);
                ::GlobalUnlock(hmem);
                if (::SetClipboardData(CF_UNICODETEXT, hmem) != nullptr) {
                    ok = true;
                    hmem = nullptr;  // Ownership transferred to the clipboard
                }
            }
            if (hmem) ::GlobalFree(hmem);
        }
    }
    ::CloseClipboard();
    return ok;
}

std::string SafeJsonString(const nlohmann::json& j, const char* key, const std::string& fallback) {
    if (!j.is_object()) return fallback;
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : fallback;
}

float SafeJsonFloat(const nlohmann::json& j, const char* key, float fallback) {
    if (!j.is_object()) return fallback;
    auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return fallback;
    const double v = it->get<double>();
    return std::isfinite(v) ? static_cast<float>(v) : fallback;
}

void InstallCrashLogFilter(const std::filesystem::path& log_path) {
    wcsncpy_s(g_crash_log_path, log_path.c_str(), _TRUNCATE);
    ::SetUnhandledExceptionFilter(&UnhandledCrashFilter);
}

void SetCrashLogEnabled(bool enabled) {
    g_crash_log_enabled.store(enabled, std::memory_order_release);
}

}  // namespace hd2
