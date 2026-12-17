#include "tray_icon.hpp"

#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace hd2 {

TrayIcon::~TrayIcon() {
    Destroy();
}

HICON TrayIcon::CreateTacticalIcon(bool& owns_out) {
    owns_out = false;
    constexpr int kSz = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = kSz;
    bi.bV5Height = -kSz;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP color_bmp = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!color_bmp || !bits) {
        if (color_bmp) DeleteObject(color_bmp);
        return LoadIconW(nullptr, IDI_APPLICATION);
    }

    uint32_t* px = static_cast<uint32_t*>(bits);
    const float c = (kSz - 1) * 0.5f;
    for (int y = 0; y < kSz; ++y) {
        for (int x = 0; x < kSz; ++x) {
            const float dx = x - c;
            const float dy = y - c;
            const float r = std::hypot(dx, dy);
            uint32_t argb = 0x00000000u;
            if (r <= 14.5f) {
                if (r >= 11.5f) {
                    argb = 0xFFFACC15u;  // Tactical gold ring
                } else {
                    argb = 0xFF121620u;  // Charcoal core
                }
                // Draw a crisp upward stratagem arrow in the center
                const bool head = (y >= 7 && y <= 16 && std::fabs(dx) <= (y - 7) * 0.72f);
                const bool stem = (y > 16 && y <= 23 && std::fabs(dx) <= 2.6f);
                if (head || stem) {
                    argb = 0xFFFACC15u;
                }
            }
            px[y * kSz + x] = argb;
        }
    }

    // Zero-initialized 1bpp monochrome mask so GDI never reads uninitialized mask bits.
    std::array<uint8_t, kSz * (kSz / 8)> mask_bits{};
    HBITMAP mask_bmp = CreateBitmap(kSz, kSz, 1, 1, mask_bits.data());
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = color_bmp;
    ii.hbmMask = mask_bmp;
    HICON icon = CreateIconIndirect(&ii);

    DeleteObject(color_bmp);
    if (mask_bmp) DeleteObject(mask_bmp);
    if (icon) {
        owns_out = true;
        return icon;
    }
    return LoadIconW(nullptr, IDI_APPLICATION);
}

const wchar_t* TrayIcon::DefaultTooltip(UiLanguage lang) {
    return IsEnglish(lang)
               ? L"HD2 Stratagem Wheel (Right-click menu / Click to open settings)"
               : L"HD2 战备轮盘助手 (右键菜单 / 单击打开设置)";
}

UINT TrayIcon::TaskbarCreatedMsg() const {
    if (taskbar_created_msg_ != 0) return taskbar_created_msg_;
    static const UINT kMsg = RegisterWindowMessageW(L"TaskbarCreated");
    return kMsg;
}

bool TrayIcon::Create(HWND owner_hwnd, TrayCallbacks cb, UiLanguage lang) {
    Destroy();
    owner_hwnd_ = owner_hwnd;
    cb_ = std::move(cb);
    lang_ = lang;
    if (taskbar_created_msg_ == 0) {
        taskbar_created_msg_ = RegisterWindowMessageW(L"TaskbarCreated");
    }
    if (owner_hwnd_ && taskbar_created_msg_ != 0) {
        // Allow TaskbarCreated broadcast from medium-IL explorer.exe even when running elevated (UIPI).
        ChangeWindowMessageFilterEx(owner_hwnd_, taskbar_created_msg_, MSGFLT_ALLOW, nullptr);
    }
    icon_ = CreateTacticalIcon(owns_icon_);

    nid_ = {};
    nid_.cbSize = sizeof(NOTIFYICONDATAW);
    nid_.hWnd = owner_hwnd_;
    nid_.uID = 1;
    nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid_.uCallbackMessage = kWmTrayCallback;
    nid_.hIcon = icon_;
    wcsncpy_s(nid_.szTip, DefaultTooltip(lang_), _TRUNCATE);

    added_ = Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE;
    return added_;
}

void TrayIcon::ReaddAfterExplorerRestart() {
    if (!owner_hwnd_ || !icon_) return;
    nid_.cbSize = sizeof(NOTIFYICONDATAW);
    nid_.hWnd = owner_hwnd_;
    nid_.uID = 1;
    nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid_.uCallbackMessage = kWmTrayCallback;
    nid_.hIcon = icon_;
    if (nid_.szTip[0] == L'\0') {
        wcsncpy_s(nid_.szTip, DefaultTooltip(lang_), _TRUNCATE);
    }
    nid_.szInfo[0] = L'\0';
    nid_.szInfoTitle[0] = L'\0';
    // Try NIM_ADD (Explorer restarted). If the icon still exists (e.g. TaskbarCreated fired on DPI/monitor
    // change), refresh via NIM_MODIFY so added_ never flips false and leaves a ghost icon on exit.
    if (Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE) {
        added_ = true;
    } else if (Shell_NotifyIconW(NIM_MODIFY, &nid_) != FALSE) {
        added_ = true;
    } else {
        added_ = false;
    }
}

void TrayIcon::SetLanguage(UiLanguage lang) {
    lang_ = lang;
    UpdateTooltip(DefaultTooltip(lang_));
}

void TrayIcon::Destroy() {
    if (added_) {
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        added_ = false;
    }
    if (icon_) {
        if (owns_icon_) DestroyIcon(icon_);
        icon_ = nullptr;
        owns_icon_ = false;
    }
}

void TrayIcon::UpdateTooltip(const std::wstring& tip) {
    wcsncpy_s(nid_.szTip, tip.c_str(), _TRUNCATE);
    if (!added_) return;
    nid_.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &nid_);
}

void TrayIcon::ShowBalloon(const std::wstring& title, const std::wstring& body) {
    if (!added_) return;
    nid_.uFlags = NIF_INFO;
    nid_.dwInfoFlags = NIIF_INFO;
    wcsncpy_s(nid_.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid_.szInfo, body.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid_);
}

void TrayIcon::HandleTrayMessage(LPARAM lp, const TrayMenuState& menu_state) {
    const UINT evt = LOWORD(lp);
    if (evt == WM_LBUTTONUP) {
        if (cb_.on_open_settings) cb_.on_open_settings();
    } else if (evt == WM_RBUTTONUP) {
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        const bool en = IsEnglish(lang_);
        AppendMenuW(menu, MF_STRING, kCmdOpenSettings, en ? L"Open Settings" : L"打开设置面板");
        const wchar_t* toggle_label = en
            ? (menu_state.is_dynamic_hud_mode ? L"Switch Mode -> 4 Loadout + 6 Custom" : L"Switch Mode -> Live HUD Scan")
            : (menu_state.is_dynamic_hud_mode ? L"切换轮盘模式 -> 4自带+6自定义" : L"切换轮盘模式 -> 战局实时全识别");
        AppendMenuW(menu, MF_STRING, kCmdToggleMode, toggle_label);

        const UINT ch_flags = MF_STRING | (menu_state.crosshair_enabled ? MF_CHECKED : MF_UNCHECKED);
        AppendMenuW(menu, ch_flags, kCmdToggleCrosshair, en ? L"Tactical Crosshair" : L"辅助准星开关");

        last_menu_profile_ids_.clear();
        if (!menu_state.profiles.empty()) {
            HMENU sub = CreatePopupMenu();
            if (sub) {
                const size_t cap = std::min<size_t>(menu_state.profiles.size(), kCmdProfileMax - kCmdProfileBase + 1);
                for (size_t i = 0; i < cap; ++i) {
                    const auto& p = menu_state.profiles[i];
                    last_menu_profile_ids_.push_back(p.id);
                    const UINT pf = MF_STRING | (p.active ? MF_CHECKED : MF_UNCHECKED);
                    AppendMenuW(sub, pf, kCmdProfileBase + static_cast<UINT>(i), Utf8ToWide(p.name).c_str());
                }
                AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(sub), en ? L"Profiles" : L"配置预设");
            }
        }

        AppendMenuW(menu, MF_STRING, kCmdSyncWiki,
                    en ? L"Sync Stratagems from helldivers.wiki.gg" : L"从 helldivers.wiki.gg 同步战备库");
        AppendMenuW(menu, MF_STRING, kCmdCheckUpdate,
                    en ? L"Check for Updates (GitHub)" : L"检查软件更新 (GitHub)");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdQuit, en ? L"Quit" : L"退出程序");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(owner_hwnd_);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, owner_hwnd_, nullptr);
        PostMessageW(owner_hwnd_, WM_NULL, 0, 0);
        DestroyMenu(menu);
    }
}

bool TrayIcon::HandleCommand(UINT cmd_id) {
    if (cmd_id >= kCmdProfileBase && cmd_id <= kCmdProfileMax) {
        const size_t idx = static_cast<size_t>(cmd_id - kCmdProfileBase);
        if (idx < last_menu_profile_ids_.size() && cb_.on_switch_profile) {
            cb_.on_switch_profile(last_menu_profile_ids_[idx]);
            return true;
        }
        return false;
    }
    switch (cmd_id) {
        case kCmdOpenSettings:
            if (cb_.on_open_settings) cb_.on_open_settings();
            return true;
        case kCmdToggleMode:
            if (cb_.on_toggle_mode) cb_.on_toggle_mode();
            return true;
        case kCmdToggleCrosshair:
            if (cb_.on_toggle_crosshair) cb_.on_toggle_crosshair();
            return true;
        case kCmdSyncWiki:
            if (cb_.on_sync_wiki) cb_.on_sync_wiki();
            return true;
        case kCmdCheckUpdate:
            if (cb_.on_check_update) cb_.on_check_update();
            return true;
        case kCmdQuit:
            if (cb_.on_quit) cb_.on_quit();
            return true;
        default:
            return false;
    }
}

}  // namespace hd2
