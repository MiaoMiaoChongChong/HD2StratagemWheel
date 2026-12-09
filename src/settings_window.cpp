#include "settings_window.hpp"

#include "debug_log.hpp"
#include "tray_icon.hpp"
#include "types.hpp"

#include <dwmapi.h>
#include <shlobj.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace hd2 {

namespace {

constexpr wchar_t kSettingsWndClass[] = L"HD2StratagemWheelSettingsHostWnd";

std::string HrHex(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(hr));
    return std::string(buf);
}

template <typename Fn>
class EnvCompletedHandler final : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
public:
    explicit EnvCompletedHandler(Fn fn) : fn_(std::move(fn)) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(--ref_);
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, ICoreWebView2Environment* env) override {
        return fn_(res, env);
    }
private:
    std::atomic<long> ref_{1};
    Fn fn_;
};

template <typename Fn>
class ControllerCompletedHandler final : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
public:
    explicit ControllerCompletedHandler(Fn fn) : fn_(std::move(fn)) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(--ref_);
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, ICoreWebView2Controller* ctrl) override {
        return fn_(res, ctrl);
    }
private:
    std::atomic<long> ref_{1};
    Fn fn_;
};

template <typename Fn>
class WebMsgHandler final : public ICoreWebView2WebMessageReceivedEventHandler {
public:
    explicit WebMsgHandler(Fn fn) : fn_(std::move(fn)) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(--ref_);
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2WebMessageReceivedEventHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        return fn_(sender, args);
    }
private:
    std::atomic<long> ref_{1};
    Fn fn_;
};

std::filesystem::path GetWebViewUserDataDir() {
    PWSTR local_app = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_app);
    if (SUCCEEDED(hr) && local_app) {
        std::filesystem::path p = std::filesystem::path(local_app) / L"HD2StratagemWheel" / L"WebView2";
        CoTaskMemFree(local_app);
        return p;
    }
    if (local_app) CoTaskMemFree(local_app);
    std::error_code ec;
    auto tmp = std::filesystem::temp_directory_path(ec);
    if (!ec && !tmp.empty()) return tmp / L"HD2StratagemWheel_WV2";
    return std::filesystem::path(L"WebView2Data");
}

}  // namespace

SettingsWindow::~SettingsWindow() {
    Shutdown();
}

LRESULT CALLBACK SettingsWindow::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = reinterpret_cast<SettingsWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    if (self) {
        switch (msg) {
            case WM_SIZE:
                self->ResizeWebView();
                return 0;
            case WM_CLOSE:
                // Hide to system tray instead of exiting the wheel background service.
                self->HideToTray();
                return 0;
            case WM_TIMER:
            case TrayIcon::kWmTrayCallback:
            case WM_COMMAND:
            case (WM_APP + 60):
            case (WM_APP + 61):
            case (WM_APP + 62):
            case (WM_APP + 63):
                if (self->on_window_msg_ && self->on_window_msg_(msg, wp, lp)) {
                    return 0;
                }
                break;
            default:
                break;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool SettingsWindow::Initialize(HINSTANCE hinst,
                                HICON icon,
                                const std::filesystem::path& html_path,
                                MessageHandler on_web_message,
                                WindowForwarder on_window_msg,
                                std::string& err_out) {
    Shutdown();

    hinst_ = hinst;
    html_path_ = html_path;
    on_web_message_ = std::move(on_web_message);
    on_window_msg_ = std::move(on_window_msg);
    alive_ = std::make_shared<std::atomic<bool>>(true);

    HBRUSH bg_brush = CreateSolidBrush(RGB(13, 16, 22));
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &SettingsWindow::WndProc;
    wc.hInstance = hinst_;
    wc.hIcon = icon;
    wc.hIconSm = icon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = bg_brush;
    wc.lpszClassName = kSettingsWndClass;
    if (!RegisterClassExW(&wc)) {
        const DWORD gle = GetLastError();
        if (bg_brush) DeleteObject(bg_brush);
        if (gle != ERROR_CLASS_ALREADY_EXISTS) {
            err_out = "RegisterClassExW for settings window failed, gle=" + std::to_string(gle);
            Shutdown();
            return false;
        }
    }
    class_registered_ = true;

    const int w = 1040;
    const int h = 740;
    const int sx = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    const int sy = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    hwnd_ = CreateWindowExW(0, kSettingsWndClass, L"HD2 战备轮盘助手 — 设置面板",
                            WS_OVERLAPPEDWINDOW, sx, sy, w, h,
                            nullptr, nullptr, hinst_, this);
    if (!hwnd_) {
        err_out = "CreateWindowExW for settings window failed";
        Shutdown();
        return false;
    }

    // Enable Windows 11 dark title bar cleanly.
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd_, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));

    InitWebView2();
    return true;
}

void SettingsWindow::InitWebView2() {
    const auto user_data = GetWebViewUserDataDir();
    std::error_code ec;
    std::filesystem::create_directories(user_data, ec);

    auto alive = alive_;
    auto* env_handler = new EnvCompletedHandler([this, alive](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
        if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
        if (FAILED(hr) || !env || !hwnd_) {
            HD2_DLOG("WV2", "CreateCoreWebView2Environment failed: " + HrHex(hr));
            return hr;
        }
        env_ = env;

        auto* ctrl_handler = new ControllerCompletedHandler(
            [this, alive](HRESULT chr, ICoreWebView2Controller* ctrl) -> HRESULT {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    if (ctrl) ctrl->Close();
                    return S_OK;
                }
                if (FAILED(chr) || !ctrl || !hwnd_) {
                    if (ctrl) ctrl->Close();
                    HD2_DLOG("WV2", "CreateCoreWebView2Controller failed: " + HrHex(chr));
                    return chr;
                }
                controller_ = ctrl;
                controller_->get_CoreWebView2(&webview_);
                if (!webview_) {
                    controller_->Close();
                    controller_.Reset();
                    return E_FAIL;
                }

                Microsoft::WRL::ComPtr<ICoreWebView2Settings> settings;
                if (SUCCEEDED(webview_->get_Settings(&settings)) && settings) {
                    settings->put_IsStatusBarEnabled(FALSE);
                    settings->put_AreDefaultContextMenusEnabled(FALSE);
                    settings->put_IsZoomControlEnabled(FALSE);
                }

                // Match dark background before HTML paints (prevents white flash).
                Microsoft::WRL::ComPtr<ICoreWebView2Controller2> ctrl2;
                if (SUCCEEDED(controller_.As(&ctrl2)) && ctrl2) {
                    COREWEBVIEW2_COLOR bg{255, 13, 16, 22};
                    ctrl2->put_DefaultBackgroundColor(bg);
                }

                auto* msg_handler = new WebMsgHandler(
                    [this, alive](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                        if (!alive || !alive->load(std::memory_order_acquire)) return S_OK;
                        LPWSTR raw_json = nullptr;
                        if (SUCCEEDED(args->get_WebMessageAsJson(&raw_json)) && raw_json) {
                            std::string utf8 = WideToUtf8(raw_json);
                            CoTaskMemFree(raw_json);
                            if (on_web_message_) on_web_message_(utf8);
                        }
                        return S_OK;
                    });
                webview_->add_WebMessageReceived(msg_handler, &web_msg_token_);
                msg_handler->Release();

                webview_ready_ = true;
                ResizeWebView();
                LoadHtmlIntoWebView();
                HD2_DLOG("WV2", "WebView2 controller initialized and HTML loaded");
                return S_OK;
            });

        const HRESULT chr = env_->CreateCoreWebView2Controller(hwnd_, ctrl_handler);
        ctrl_handler->Release();
        if (FAILED(chr)) {
            HD2_DLOG("WV2", "CreateCoreWebView2Controller call failed: " + HrHex(chr));
        }
        return S_OK;
    });

    const HRESULT ehr = CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data.c_str(), nullptr, env_handler);
    env_handler->Release();
    if (FAILED(ehr)) {
        HD2_DLOG("WV2", "CreateCoreWebView2EnvironmentWithOptions call failed: " + HrHex(ehr));
    }
}

void SettingsWindow::LoadHtmlIntoWebView() {
    if (!webview_) return;
    std::ifstream ifs(html_path_, std::ios::binary);
    if (ifs) {
        std::ostringstream oss;
        oss << ifs.rdbuf();
        const std::wstring html_w = Utf8ToWide(oss.str());
        webview_->NavigateToString(html_w.c_str());
    } else {
        const std::wstring fallback =
            L"<html><body style='background:#0d1016;color:#facc15;font-family:sans-serif;padding:32px'>"
            L"<h2>未找到界面文件 ui/index.html</h2>"
            L"<p>请确认程序同级目录存在 ui\\index.html。</p></body></html>";
        webview_->NavigateToString(fallback.c_str());
    }
}

void SettingsWindow::ResizeWebView() {
    if (!controller_ || !hwnd_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    controller_->put_Bounds(rc);
}

void SettingsWindow::ShowAndFocus() {
    if (!hwnd_) return;
    if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
    else ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    ResizeWebView();
}

void SettingsWindow::HideToTray() {
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
}

bool SettingsWindow::IsVisible() const {
    return hwnd_ && IsWindowVisible(hwnd_);
}

void SettingsWindow::MarkUiReady() {
    ui_script_ready_ = true;
    if (!webview_ready_ || !webview_ || pending_json_queue_.empty()) return;
    auto queued = std::move(pending_json_queue_);
    pending_json_queue_.clear();
    for (const auto& payload : queued) {
        const std::wstring w = Utf8ToWide(payload);
        webview_->PostWebMessageAsJson(w.c_str());
    }
}

void SettingsWindow::PostJsonToUi(const std::string& json_utf8) {
    if (!webview_ready_ || !ui_script_ready_ || !webview_) {
        if (pending_json_queue_.size() >= 16) {
            pending_json_queue_.erase(pending_json_queue_.begin());
        }
        pending_json_queue_.push_back(json_utf8);
        return;
    }
    const std::wstring w = Utf8ToWide(json_utf8);
    webview_->PostWebMessageAsJson(w.c_str());
}

void SettingsWindow::Shutdown() {
    if (alive_) {
        alive_->store(false, std::memory_order_release);
    }
    ui_script_ready_ = false;
    pending_json_queue_.clear();
    if (webview_ && web_msg_token_.value != 0) {
        webview_->remove_WebMessageReceived(web_msg_token_);
        web_msg_token_.value = 0;
    }
    if (controller_) {
        controller_->Close();
        controller_.Reset();
    }
    webview_.Reset();
    env_.Reset();
    webview_ready_ = false;
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (class_registered_ && hinst_) {
        UnregisterClassW(kSettingsWndClass, hinst_);
        class_registered_ = false;
    }
}

}  // namespace hd2
