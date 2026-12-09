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
    using WindowForwarder = std::function<bool(UINT msg, WPARAM wp, LPARAM lp)>;

    SettingsWindow() = default;
    ~SettingsWindow();

    SettingsWindow(const SettingsWindow&) = delete;
    SettingsWindow& operator=(const SettingsWindow&) = delete;

    bool Initialize(HINSTANCE hinst,
                    HICON icon,
                    const std::filesystem::path& html_path,
                    MessageHandler on_web_message,
                    WindowForwarder on_window_msg,
                    std::string& err_out);

    void ShowAndFocus();
    void HideToTray();
    bool IsVisible() const;

    // Called once the UI SPA posts its "init" handshake so queued messages are flushed safely.
    void MarkUiReady();

    // Sends JSON payload to the WebView2 SPA via PostWebMessageAsJson.
    void PostJsonToUi(const std::string& json_utf8);

    HWND Handle() const { return hwnd_; }
    void Shutdown();

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void InitWebView2();
    void ResizeWebView();
    void LoadHtmlIntoWebView();

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    bool class_registered_ = false;
    std::filesystem::path html_path_;
    MessageHandler on_web_message_;
    WindowForwarder on_window_msg_;

    std::shared_ptr<std::atomic<bool>> alive_;

    Microsoft::WRL::ComPtr<ICoreWebView2Environment> env_;
    Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller_;
    Microsoft::WRL::ComPtr<ICoreWebView2> webview_;
    EventRegistrationToken web_msg_token_{};
    bool webview_ready_ = false;
    bool ui_script_ready_ = false;
    std::vector<std::string> pending_json_queue_;
};

}  // namespace hd2
