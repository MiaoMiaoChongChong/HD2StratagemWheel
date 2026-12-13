#include "settings_window.hpp"

#include "tray_icon.hpp"
#include "types.hpp"

#include <dwmapi.h>
#include <shlobj.h>

#include <atomic>
#include <fstream>
#include <sstream>

namespace hd2 {

namespace {

constexpr wchar_t kSettingsWndClass[] = L"HD2StratagemWheelSettingsHostWnd";

// Lightweight standard-C++ COM callback wrapper (zero ATL/WIL dependencies).
template <typename Interface, typename Fn>
class ComCallback final : public Interface {
public:
    explicit ComCallback(Fn fn) : fn_(std::move(fn)) {}

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(ref_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(Interface)) {
            *ppv = static_cast<Interface*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    template <typename... Args>
    HRESULT InvokeImpl(Args&&... args) {
        return fn_(std::forward<Args>(args)...);
    }

private:
    std::atomic<long> ref_{1};
    Fn fn_;
};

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
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_app)) && local_app) {
        std::filesystem::path p = std::filesystem::path(local_app) / L"HD2StratagemWheel" / L"WebView2";
        CoTaskMemFree(local_app);
        return p;
    }
    return std::filesystem::temp_directory_path() / L"HD2StratagemWheel_WV2";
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

    if (self) {
        switch (msg) {
            case WM_SIZE:
                self->ResizeWebView();
                return 0;
            case WM_CLOSE:
                // Hide to system tray instead of exiting the wheel background service.
                self->HideToTray();
                return 0;
            case TrayIcon::kWmTrayCallback:
            case WM_COMMAND:
            case WM_TIMER:
            case (WM_APP + 60):
            case (WM_APP + 61):
            case (WM_APP + 62):
                if (self->on_tray_or_cmd_) self->on_tray_or_cmd_(msg, wp, lp);
                return 0;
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
                                TrayForwarder on_tray_or_cmd,
                                std::string& err_out,
                                const std::wstring& initial_title) {
    hinst_ = hinst;
    html_path_ = html_path;
    on_web_message_ = std::move(on_web_message);
    on_tray_or_cmd_ = std::move(on_tray_or_cmd);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &SettingsWindow::WndProc;
    wc.hInstance = hinst_;
    wc.hIcon = icon;
    wc.hIconSm = icon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    HBRUSH bg_brush = CreateSolidBrush(RGB(13, 16, 22));
    wc.hbrBackground = bg_brush;
    wc.lpszClassName = kSettingsWndClass;
    if (!RegisterClassExW(&wc)) {
        const DWORD gle = GetLastError();
        if (bg_brush) DeleteObject(bg_brush);
        if (gle != ERROR_CLASS_ALREADY_EXISTS) {
            err_out = "RegisterClassExW for settings window failed";
            return false;
        }
    }
    class_registered_ = true;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT work{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    if (HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)) {
        if (GetMonitorInfoW(mon, &mi)) work = mi.rcWork;
    }
    const int work_w = (work.right - work.left) > 640 ? static_cast<int>(work.right - work.left) : 640;
    const int work_h = (work.bottom - work.top) > 480 ? static_cast<int>(work.bottom - work.top) : 480;
    const UINT sys_dpi = GetDpiForSystem();
    const int dpi = (sys_dpi > 0) ? static_cast<int>(sys_dpi) : 96;
    const int max_w = static_cast<int>(work_w * 0.90f);
    const int max_h = static_cast<int>(work_h * 0.90f);
    const int scaled_w = MulDiv(1080, dpi, 96);
    const int scaled_h = MulDiv(760, dpi, 96);
    const int w = (scaled_w < max_w) ? scaled_w : max_w;
    const int h = (scaled_h < max_h) ? scaled_h : max_h;
    const int sx = work.left + (work_w - w) / 2;
    const int sy = work.top + (work_h - h) / 2;

    hwnd_ = CreateWindowExW(0, kSettingsWndClass, initial_title.c_str(),
                            WS_OVERLAPPEDWINDOW, sx, sy, w, h,
                            nullptr, nullptr, hinst_, this);
    if (!hwnd_) {
        err_out = "CreateWindowExW for settings window failed";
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

    // Disable WebView2 GPU hardware acceleration (scoped to this process only) so the settings
    // panel does not keep a Chromium GPU process attached to the graphics driver while gaming.
    wchar_t existing_args[1024]{};
    const DWORD existing_len = GetEnvironmentVariableW(
        L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", existing_args, _countof(existing_args));
    std::wstring args = (existing_len > 0 && existing_len < _countof(existing_args))
                            ? std::wstring(existing_args, existing_len)
                            : std::wstring();
    if (args.find(L"--disable-gpu") == std::wstring::npos) {
        if (!args.empty()) args += L" ";
        args += L"--disable-gpu";
        SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", args.c_str());
    }

    auto* env_handler = new EnvCompletedHandler([this](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
        if (FAILED(hr) || !env || !hwnd_) return hr;
        env_ = env;

        auto* ctrl_handler = new ControllerCompletedHandler(
            [this](HRESULT chr, ICoreWebView2Controller* ctrl) -> HRESULT {
                if (FAILED(chr) || !ctrl || !hwnd_) return chr;
                controller_ = ctrl;
                controller_->get_CoreWebView2(&webview_);
                if (!webview_) return E_FAIL;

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
                    [this](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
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
                controller_->put_IsVisible(IsWindowVisible(hwnd_) ? TRUE : FALSE);
                ResizeWebView();
                LoadHtmlIntoWebView();

                if (!pending_json_.empty()) {
                    PostJsonToUi(pending_json_);
                    pending_json_.clear();
                }
                return S_OK;
            });

        env_->CreateCoreWebView2Controller(hwnd_, ctrl_handler);
        ctrl_handler->Release();
        return S_OK;
    });

    CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data.c_str(), nullptr, env_handler);
    env_handler->Release();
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
            L"<html><body style='background:#0d1016;color:#facc15;font-family:\"Segoe UI\",sans-serif;padding:32px'>"
            L"<h2>未找到界面文件 ui/index.html</h2>"
            L"<p>请确认程序同级目录存在 ui\\index.html。</p>"
            L"<hr style='border-color:#273145;margin:20px 0'/>"
            L"<h2>UI file not found: ui/index.html</h2>"
            L"<p>Please make sure ui\\index.html exists next to the executable.</p></body></html>";
        webview_->NavigateToString(fallback.c_str());
    }
}

void SettingsWindow::ResizeWebView() {
    if (!controller_ || !hwnd_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    controller_->put_Bounds(rc);
}

void SettingsWindow::SetTitle(const std::wstring& title) {
    if (hwnd_) SetWindowTextW(hwnd_, title.c_str());
}

void SettingsWindow::ShowAndFocus() {
    if (!hwnd_) return;
    if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
    else ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    if (controller_) controller_->put_IsVisible(TRUE);
    ResizeWebView();
}

void SettingsWindow::HideToTray() {
    if (controller_) controller_->put_IsVisible(FALSE);
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
}

bool SettingsWindow::IsVisible() const {
    return hwnd_ && IsWindowVisible(hwnd_);
}

void SettingsWindow::PostJsonToUi(const std::string& json_utf8) {
    if (!webview_ready_ || !webview_) {
        pending_json_ = json_utf8;
        return;
    }
    const std::wstring w = Utf8ToWide(json_utf8);
    webview_->PostWebMessageAsJson(w.c_str());
}

void SettingsWindow::Shutdown() {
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
