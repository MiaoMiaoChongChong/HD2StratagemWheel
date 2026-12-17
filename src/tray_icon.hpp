#pragma once

#include "types.hpp"

#include <windows.h>
#include <shellapi.h>

#include <functional>
#include <string>
#include <vector>

namespace hd2 {

struct TrayProfileItem {
    std::string id;
    std::string name;
    bool active = false;
};

struct TrayMenuState {
    bool is_dynamic_hud_mode = true;
    bool crosshair_enabled = false;
    std::vector<TrayProfileItem> profiles;
};

struct TrayCallbacks {
    std::function<void()> on_open_settings;
    std::function<void()> on_toggle_mode;
    std::function<void()> on_toggle_crosshair;
    std::function<void(const std::string& profile_id)> on_switch_profile;
    std::function<void()> on_sync_wiki;
    std::function<void()> on_check_update;
    std::function<void()> on_quit;
};

class TrayIcon {
public:
    static constexpr UINT kWmTrayCallback = WM_APP + 50;
    static constexpr UINT kCmdOpenSettings = 1001;
    static constexpr UINT kCmdToggleMode = 1002;
    static constexpr UINT kCmdSyncWiki = 1003;
    static constexpr UINT kCmdQuit = 1004;
    static constexpr UINT kCmdToggleCrosshair = 1005;
    static constexpr UINT kCmdCheckUpdate = 1006;
    static constexpr UINT kCmdProfileBase = 1100;
    static constexpr UINT kCmdProfileMax = 1199;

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
    void HandleTrayMessage(LPARAM lp, const TrayMenuState& menu_state);
    bool HandleCommand(UINT cmd_id);

    // Explorer restart recovery: forward TaskbarCreatedMsg() from WndProc to ReaddAfterExplorerRestart().
    UINT TaskbarCreatedMsg() const;
    void ReaddAfterExplorerRestart();

    HICON IconHandle() const { return icon_; }

private:
    static HICON CreateTacticalIcon(bool& owns_out);
    static const wchar_t* DefaultTooltip(UiLanguage lang);

    HWND owner_hwnd_ = nullptr;
    HICON icon_ = nullptr;
    bool owns_icon_ = false;
    NOTIFYICONDATAW nid_{};
    bool added_ = false;
    UINT taskbar_created_msg_ = 0;
    UiLanguage lang_ = UiLanguage::ZhCn;
    TrayCallbacks cb_{};
    std::vector<std::string> last_menu_profile_ids_;
};

}  // namespace hd2
