#pragma once

#include <nlohmann/json.hpp>
#include <windows.h>

#include <filesystem>
#include <string>

namespace hd2 {

void DisableBackgroundTimerThrottling();

struct ComScope {
    HRESULT hr = E_FAIL;
    ComScope();
    ~ComScope();
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
};

struct RoMtaScope {
    HRESULT hr = E_FAIL;
    RoMtaScope();
    ~RoMtaScope();
    RoMtaScope(const RoMtaScope&) = delete;
    RoMtaScope& operator=(const RoMtaScope&) = delete;
};

HANDLE CreateHudHighResWaitTimer();
std::filesystem::path ResolveBaseDir();

std::string TimeStampHms();
std::string TimeStampFullMs();
std::string TimeStampFileCompact();

bool CopyUtf8ToClipboard(HWND owner, const std::string& utf8);

std::string SafeJsonString(const nlohmann::json& j, const char* key, const std::string& fallback = "");
float SafeJsonFloat(const nlohmann::json& j, const char* key, float fallback);

void InstallCrashLogFilter(const std::filesystem::path& log_path);
void SetCrashLogEnabled(bool enabled);

}  // namespace hd2
