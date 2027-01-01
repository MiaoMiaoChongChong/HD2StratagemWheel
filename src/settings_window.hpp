#pragma once

#include <windows.h>
#include <objbase.h>
#include <WebView2.h>
#include <wrl/client.h>

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hd2 {

class SettingsWindow {
public:
    using MessageHandler = std::function<void(const std::string& json_utf8)>;
    using TrayForwarder = std::function<void(UINT msg, WPARAM wp, LPARAM lp)>;

    SettingsWindow() = default;
    ~SettingsWindow();

    SettingsWindow(const SettingsWindow&) = delete;
    SettingsWindow& operator=(const SettingsWindow&) = delete;

    static constexpr wchar_t kUiVirtualHost[] = L"hd2-ui.local";
    static constexpr wchar_t kDataVirtualHost[] = L"hd2-data.local";

    bool Initialize(HINSTANCE hinst,
                    HICON icon,
                    const std::filesystem::path& html_path,
                    MessageHandler on_web_message,
                    TrayForwarder on_tray_or_cmd,
                    std::string& err_out,
                    const std::wstring& initial_title = L"HD2 战备轮盘助手 — 设置面板",
                    const std::filesystem::path& data_dir = {});

    void SetTitle(const std::wstring& title);
    void ShowAndFocus();
    void HideToTray();
    bool IsVisible() const;

    // Sends JSON payload to the WebView2 SPA via PostWebMessageAsJson.
    void PostJsonToUi(const std::string& json_utf8);

    HWND Handle() const { return hwnd_; }
    void Shutdown();

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void InitWebView2();
    void ResizeWebView();
    void LoadHtmlIntoWebView();
    void FlushPendingJson();
    void SuspendWebView();
    void ResumeWebView();
    void ShowWebViewInitError(HRESULT hr);

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    HBRUSH bg_brush_ = nullptr;
    UINT taskbar_created_msg_ = 0;
    bool class_registered_ = false;
    bool webview_error_shown_ = false;
    std::filesystem::path html_path_;
    std::filesystem::path ui_dir_;
    std::filesystem::path data_dir_;
    bool virtual_host_mapped_ = false;
    MessageHandler on_web_message_;
    TrayForwarder on_tray_or_cmd_;

    Microsoft::WRL::ComPtr<ICoreWebView2Environment> env_;
    Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller_;
    Microsoft::WRL::ComPtr<ICoreWebView2> webview_;
    EventRegistrationToken web_msg_token_{};
    EventRegistrationToken nav_starting_token_{};
    EventRegistrationToken nav_completed_token_{};
    EventRegistrationToken process_failed_token_{};
    uint64_t last_process_recovery_tick_ = 0;
    bool webview_ready_ = false;
    bool navigation_completed_ = false;
    bool webview_suspended_ = false;
    std::vector<std::string> pending_json_queue_;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
};

}  // namespace hd2
