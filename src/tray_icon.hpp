#pragma once

#include "types.hpp"

#include <windows.h>
#include <shellapi.h>

#include <functional>
#include <string>

namespace hd2 {

struct TrayCallbacks {
    std::function<void()> on_open_settings;
    std::function<void()> on_toggle_mode;
    std::function<void()> on_sync_wiki;
    std::function<void()> on_quit;
};

class TrayIcon {
public:
    static constexpr UINT kWmTrayCallback = WM_APP + 50;
    static constexpr UINT kCmdOpenSettings = 1001;
    static constexpr UINT kCmdToggleMode = 1002;
    static constexpr UINT kCmdSyncWiki = 1003;
    static constexpr UINT kCmdQuit = 1004;

    TrayIcon() = default;
    ~TrayIcon();

    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    bool Create(HWND owner_hwnd, TrayCallbacks cb, UiLanguage lang = UiLanguage::ZhCn);
    void Destroy();
    void SetLanguage(UiLanguage lang);
    void UpdateTooltip(const std::wstring& tip);
    void ShowBalloon(const std::wstring& title, const std::wstring& body);

    // Call from owner_hwnd's WndProc on kWmTrayCallback and WM_COMMAND.
    void HandleTrayMessage(LPARAM lp, bool is_dynamic_hud_mode);
    bool HandleCommand(UINT cmd_id);

    HICON IconHandle() const { return icon_; }

private:
    static HICON CreateTacticalIcon(bool& owns_out);

    HWND owner_hwnd_ = nullptr;
    HICON icon_ = nullptr;
    bool owns_icon_ = false;
    NOTIFYICONDATAW nid_{};
    bool added_ = false;
    UiLanguage lang_ = UiLanguage::ZhCn;
    TrayCallbacks cb_{};
};

}  // namespace hd2
