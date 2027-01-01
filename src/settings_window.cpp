#include "settings_window.hpp"

#include "tray_icon.hpp"
#include "types.hpp"

#include <dwmapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace hd2 {

namespace {

constexpr wchar_t kSettingsWndClass[] = L"HD2StratagemWheelSettingsHostWnd";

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

template <typename Fn>
class NavStartingHandler final : public ICoreWebView2NavigationStartingEventHandler {
public:
    explicit NavStartingHandler(Fn fn) : fn_(std::move(fn)) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(--ref_);
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2NavigationStartingEventHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2NavigationStartingEventArgs* args) override {
        return fn_(sender, args);
    }
private:
    std::atomic<long> ref_{1};
    Fn fn_;
};

template <typename Fn>
class NavCompletedHandler final : public ICoreWebView2NavigationCompletedEventHandler {
public:
    explicit NavCompletedHandler(Fn fn) : fn_(std::move(fn)) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(--ref_);
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2NavigationCompletedEventHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) override {
        return fn_(sender, args);
    }
private:
    std::atomic<long> ref_{1};
    Fn fn_;
};

template <typename Fn>
class ProcessFailedHandler final : public ICoreWebView2ProcessFailedEventHandler {
public:
    explicit ProcessFailedHandler(Fn fn) : fn_(std::move(fn)) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(--ref_);
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2ProcessFailedEventHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2ProcessFailedEventArgs* args) override {
        return fn_(sender, args);
    }
private:
    std::atomic<long> ref_{1};
    Fn fn_;
};

template <typename Fn>
class TrySuspendCompletedHandler final : public ICoreWebView2TrySuspendCompletedHandler {
public:
    explicit TrySuspendCompletedHandler(Fn fn) : fn_(std::move(fn)) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(--ref_);
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2TrySuspendCompletedHandler) {
            *ppv = this; AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT res, BOOL is_successful) override {
        return fn_(res, is_successful);
    }
private:
    std::atomic<long> ref_{1};
    Fn fn_;
};

constexpr size_t kMaxPendingJsonQueue = 16;

bool IsStateJsonPayload(const std::string& json_utf8) {
    return json_utf8.find("\"type\":\"state\"") != std::string::npos ||
           json_utf8.find("\"type\": \"state\"") != std::string::npos;
}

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
        if (self->taskbar_created_msg_ != 0 && msg == self->taskbar_created_msg_) {
            if (self->on_tray_or_cmd_) self->on_tray_or_cmd_(msg, wp, lp);
            return 0;
        }
        if (msg >= (WM_APP + 60) && msg <= (WM_APP + 99)) {
            if (self->on_tray_or_cmd_) self->on_tray_or_cmd_(msg, wp, lp);
            return 0;
        }
        switch (msg) {
            case WM_SHOWWINDOW:
                // Restore WebView2 visibility & resume from tray suspension when shown externally
                // (e.g. single-instance ShowWindow(SW_RESTORE)) and notify host to flush dirty UI state.
                if (wp == TRUE) {
                    self->ResumeWebView();
                    if (self->controller_) {
                        self->controller_->put_IsVisible(TRUE);
                        self->ResizeWebView();
                    }
                    if (self->on_tray_or_cmd_) self->on_tray_or_cmd_(msg, wp, lp);
                }
                break;
            case WM_GETMINMAXINFO: {
                auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
                if (mmi) {
                    const UINT wnd_dpi = GetDpiForWindow(hwnd);
                    const int dpi = (wnd_dpi > 0) ? static_cast<int>(wnd_dpi) : 96;
                    int min_w = MulDiv(860, dpi, 96);
                    int min_h = MulDiv(580, dpi, 96);

                    // Clamp minimum track size to the current monitor's work area so high-DPI small screens
                    // (e.g. 1080p@200% or 768p@150%) never push bottom buttons off-screen or block resizing.
                    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                    MONITORINFO mi{};
                    mi.cbSize = sizeof(mi);
                    RECT work{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
                    if (mon && GetMonitorInfoW(mon, &mi)) {
                        work = mi.rcWork;
                    }
                    const int work_w = static_cast<int>(work.right - work.left);
                    const int work_h = static_cast<int>(work.bottom - work.top);
                    if (work_w > 0) {
                        const int cap_w = (work_w > 360) ? (work_w - 40) : work_w;
                        if (min_w > cap_w) min_w = cap_w;
                    }
                    if (work_h > 0) {
                        const int cap_h = (work_h > 300) ? (work_h - 40) : work_h;
                        if (min_h > cap_h) min_h = cap_h;
                    }
                    mmi->ptMinTrackSize.x = min_w;
                    mmi->ptMinTrackSize.y = min_h;
                }
                return 0;
            }
            case WM_DPICHANGED: {
                if (const auto* suggested = reinterpret_cast<const RECT*>(lp)) {
                    SetWindowPos(hwnd, nullptr,
                                 suggested->left, suggested->top,
                                 suggested->right - suggested->left,
                                 suggested->bottom - suggested->top,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
                self->ResizeWebView();
                return 0;
            }
            case WM_SIZE:
                self->ResizeWebView();
                return 0;
            case WM_CLOSE:
                // Hide to system tray instead of exiting the wheel background service.
                self->HideToTray();
                return 0;
            case WM_DISPLAYCHANGE:
                if (self->on_tray_or_cmd_) self->on_tray_or_cmd_(msg, wp, lp);
                break;
            case TrayIcon::kWmTrayCallback:
            case WM_COMMAND:
            case WM_TIMER:
            case (WM_APP + 60):
            case (WM_APP + 61):
            case (WM_APP + 62):
            case (WM_APP + 63):
            case (WM_APP + 64):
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
                                const std::wstring& initial_title,
                                const std::filesystem::path& data_dir) {
    hinst_ = hinst;
    html_path_ = html_path;
    ui_dir_ = html_path_.parent_path();
    data_dir_ = data_dir.empty() ? (ui_dir_.parent_path() / L"data") : data_dir;
    virtual_host_mapped_ = false;
    on_web_message_ = std::move(on_web_message);
    on_tray_or_cmd_ = std::move(on_tray_or_cmd);
    taskbar_created_msg_ = RegisterWindowMessageW(L"TaskbarCreated");
    webview_error_shown_ = false;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &SettingsWindow::WndProc;
    wc.hInstance = hinst_;
    wc.hIcon = icon;
    wc.hIconSm = icon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    bg_brush_ = CreateSolidBrush(RGB(13, 16, 22));
    wc.hbrBackground = bg_brush_;
    wc.lpszClassName = kSettingsWndClass;
    if (!RegisterClassExW(&wc)) {
        const DWORD gle = GetLastError();
        if (bg_brush_) {
            DeleteObject(bg_brush_);
            bg_brush_ = nullptr;
        }
        if (gle != ERROR_CLASS_ALREADY_EXISTS) {
            err_out = "RegisterClassExW for settings window failed";
            return false;
        }
    }
    class_registered_ = true;

    auto compute_centered_rect = [](HMONITOR mon, int dpi, RECT& out_rc) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        RECT work{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        if (mon && GetMonitorInfoW(mon, &mi)) {
            work = mi.rcWork;
        }
        const int work_w = (work.right - work.left) > 640 ? static_cast<int>(work.right - work.left) : 640;
        const int work_h = (work.bottom - work.top) > 480 ? static_cast<int>(work.bottom - work.top) : 480;
        const int max_w = static_cast<int>(work_w * 0.90f);
        const int max_h = static_cast<int>(work_h * 0.90f);
        const int scaled_w = MulDiv(1080, dpi, 96);
        const int scaled_h = MulDiv(760, dpi, 96);
        const int w = (scaled_w < max_w) ? scaled_w : max_w;
        const int h = (scaled_h < max_h) ? scaled_h : max_h;
        const int sx = work.left + (work_w - w) / 2;
        const int sy = work.top + (work_h - h) / 2;
        out_rc = {sx, sy, sx + w, sy + h};
    };

    POINT cur{};
    HMONITOR init_mon = GetCursorPos(&cur)
                            ? MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST)
                            : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    const UINT sys_dpi = GetDpiForSystem();
    const int init_dpi = (sys_dpi > 0) ? static_cast<int>(sys_dpi) : 96;
    RECT init_rc{};
    compute_centered_rect(init_mon, init_dpi, init_rc);

    hwnd_ = CreateWindowExW(0, kSettingsWndClass, initial_title.c_str(),
                            WS_OVERLAPPEDWINDOW,
                            init_rc.left, init_rc.top,
                            init_rc.right - init_rc.left, init_rc.bottom - init_rc.top,
                            nullptr, nullptr, hinst_, this);
    if (!hwnd_) {
        err_out = "CreateWindowExW for settings window failed";
        Shutdown();
        return false;
    }

    if (taskbar_created_msg_ != 0) {
        ChangeWindowMessageFilterEx(hwnd_, taskbar_created_msg_, MSGFLT_ALLOW, nullptr);
    }

    // Re-scale using exact per-monitor window DPI if the target monitor differs from system DPI.
    const UINT wnd_dpi = GetDpiForWindow(hwnd_);
    if (wnd_dpi > 0 && static_cast<int>(wnd_dpi) != init_dpi) {
        HMONITOR actual_mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        RECT dpi_rc{};
        compute_centered_rect(actual_mon ? actual_mon : init_mon, static_cast<int>(wnd_dpi), dpi_rc);
        SetWindowPos(hwnd_, nullptr,
                     dpi_rc.left, dpi_rc.top,
                     dpi_rc.right - dpi_rc.left, dpi_rc.bottom - dpi_rc.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }

    // Enable Windows 11 dark title bar cleanly.
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd_, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));

    InitWebView2();
    return true;
}

void SettingsWindow::ShowWebViewInitError(HRESULT hr) {
    if (webview_error_shown_) return;
    webview_error_shown_ = true;

    wchar_t code_buf[32]{};
    std::swprintf(code_buf, _countof(code_buf), L"0x%08lX", static_cast<unsigned long>(hr));

    std::wstring msg =
        L"设置面板 WebView2 初始化失败（错误码 " + std::wstring(code_buf) + L"）。\n\n"
        L"常见原因：\n"
        L"1. 系统尚未安装或损坏了 Microsoft Edge WebView2 Runtime。\n"
        L"2. 本地用户数据目录权限不匹配（例如先以管理员运行后再以普通权限启动）。\n\n"
        L"提示：后台战备轮盘与快捷键仍可正常使用，可通过系统托盘菜单操作。\n\n"
        L"---\n"
        L"Settings UI WebView2 failed to initialize (HRESULT " + std::wstring(code_buf) + L").\n"
        L"Common causes:\n"
        L"1. Microsoft Edge WebView2 Runtime is missing or corrupted.\n"
        L"2. User-data folder permission mismatch (e.g. elevated vs non-elevated launch).\n"
        L"Note: The background wheel & hotkeys remain available via the system tray icon.";

    MessageBoxW(IsWindow(hwnd_) ? hwnd_ : nullptr,
                msg.c_str(),
                L"HD2 Stratagem Wheel — WebView2",
                MB_ICONWARNING | MB_OK);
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

    auto alive = alive_;
    alive->store(true, std::memory_order_release);

    auto* env_handler = new EnvCompletedHandler([this, alive](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
        if (!alive->load(std::memory_order_acquire) || !hwnd_) return hr;
        if (FAILED(hr) || !env) {
            ShowWebViewInitError(FAILED(hr) ? hr : E_FAIL);
            return hr;
        }
        env_ = env;

        auto* ctrl_handler = new ControllerCompletedHandler(
            [this, alive](HRESULT chr, ICoreWebView2Controller* ctrl) -> HRESULT {
                if (!alive->load(std::memory_order_acquire) || !hwnd_) return chr;
                if (FAILED(chr) || !ctrl) {
                    ShowWebViewInitError(FAILED(chr) ? chr : E_FAIL);
                    return chr;
                }
                controller_ = ctrl;
                controller_->get_CoreWebView2(&webview_);
                if (!webview_) {
                    ShowWebViewInitError(E_FAIL);
                    return E_FAIL;
                }

                Microsoft::WRL::ComPtr<ICoreWebView2Settings> settings;
                if (SUCCEEDED(webview_->get_Settings(&settings)) && settings) {
                    settings->put_IsStatusBarEnabled(FALSE);
                    settings->put_AreDefaultContextMenusEnabled(FALSE);
                    settings->put_IsZoomControlEnabled(FALSE);
                    Microsoft::WRL::ComPtr<ICoreWebView2Settings3> settings3;
                    if (SUCCEEDED(settings.As(&settings3)) && settings3) {
                        // Prevent F5 / Ctrl+R / Mouse X1 from reloading & blanking the NavigateToString SPA.
                        settings3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
                    }
                }

                // Match dark background before HTML paints (prevents white flash).
                Microsoft::WRL::ComPtr<ICoreWebView2Controller2> ctrl2;
                if (SUCCEEDED(controller_.As(&ctrl2)) && ctrl2) {
                    COREWEBVIEW2_COLOR bg{255, 13, 16, 22};
                    ctrl2->put_DefaultBackgroundColor(bg);
                }

                // Prevent external file drag-and-drop from navigating away from the embedded settings SPA.
                Microsoft::WRL::ComPtr<ICoreWebView2Controller4> ctrl4;
                if (SUCCEEDED(controller_.As(&ctrl4)) && ctrl4) {
                    ctrl4->put_AllowExternalDrop(FALSE);
                }

                // Map local ui/ and data/ folders onto virtual HTTPS hosts so the Settings SPA can load
                // modular CSS/JS assets and serve cached 96x96 stratagem icons directly with zero Base64 overhead.
                virtual_host_mapped_ = false;
                Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
                if (SUCCEEDED(webview_.As(&webview3)) && webview3) {
                    std::error_code map_ec;
                    if (!ui_dir_.empty() && std::filesystem::is_directory(ui_dir_, map_ec) && !map_ec) {
                        const std::wstring ui_abs = std::filesystem::absolute(ui_dir_, map_ec).wstring();
                        if (!map_ec &&
                            SUCCEEDED(webview3->SetVirtualHostNameToFolderMapping(
                                kUiVirtualHost, ui_abs.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW))) {
                            virtual_host_mapped_ = true;
                        }
                    }
                    if (!data_dir_.empty()) {
                        std::filesystem::create_directories(data_dir_, map_ec);
                        map_ec.clear();
                        const std::wstring data_abs = std::filesystem::absolute(data_dir_, map_ec).wstring();
                        if (!map_ec) {
                            webview3->SetVirtualHostNameToFolderMapping(
                                kDataVirtualHost, data_abs.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                        }
                    }
                }

                auto* msg_handler = new WebMsgHandler(
                    [this, alive](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                        if (!alive->load(std::memory_order_acquire)) return S_OK;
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

                auto* nav_start_handler = new NavStartingHandler(
                    [this, alive](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                        if (!alive->load(std::memory_order_acquire) || !args) return S_OK;
                        LPWSTR uri_raw = nullptr;
                        if (SUCCEEDED(args->get_Uri(&uri_raw)) && uri_raw) {
                            std::wstring uri(uri_raw);
                            CoTaskMemFree(uri_raw);
                            const bool allowed =
                                uri.rfind(L"https://hd2-ui.local/", 0) == 0 ||
                                uri.rfind(L"about:", 0) == 0 ||
                                uri.rfind(L"data:", 0) == 0;
                            if (!allowed) {
                                args->put_Cancel(TRUE);
                            }
                        }
                        return S_OK;
                    });
                webview_->add_NavigationStarting(nav_start_handler, &nav_starting_token_);
                nav_start_handler->Release();

                auto* nav_handler = new NavCompletedHandler(
                    [this, alive](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT {
                        if (!alive->load(std::memory_order_acquire) || !webview_) return S_OK;
                        navigation_completed_ = true;
                        FlushPendingJson();
                        return S_OK;
                    });
                webview_->add_NavigationCompleted(nav_handler, &nav_completed_token_);
                nav_handler->Release();

                auto* pf_handler = new ProcessFailedHandler(
                    [this, alive](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                        if (!alive->load(std::memory_order_acquire) || !hwnd_) return S_OK;
                        COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
                        if (args) args->get_ProcessFailedKind(&kind);
                        const uint64_t now = GetTickCount64();
                        if (last_process_recovery_tick_ != 0 && (now - last_process_recovery_tick_) < 3000u) {
                            return S_OK;
                        }
                        last_process_recovery_tick_ = now;
                        if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) {
                            if (webview_) {
                                if (web_msg_token_.value != 0) {
                                    webview_->remove_WebMessageReceived(web_msg_token_);
                                    web_msg_token_.value = 0;
                                }
                                if (nav_starting_token_.value != 0) {
                                    webview_->remove_NavigationStarting(nav_starting_token_);
                                    nav_starting_token_.value = 0;
                                }
                                if (nav_completed_token_.value != 0) {
                                    webview_->remove_NavigationCompleted(nav_completed_token_);
                                    nav_completed_token_.value = 0;
                                }
                                if (process_failed_token_.value != 0) {
                                    webview_->remove_ProcessFailed(process_failed_token_);
                                    process_failed_token_.value = 0;
                                }
                            }
                            if (controller_) {
                                controller_->Close();
                                controller_.Reset();
                            }
                            webview_.Reset();
                            env_.Reset();
                            webview_ready_ = false;
                            navigation_completed_ = false;
                            webview_suspended_ = false;
                            virtual_host_mapped_ = false;
                            InitWebView2();
                        } else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED ||
                                   kind == COREWEBVIEW2_PROCESS_FAILED_KIND_FRAME_RENDER_PROCESS_EXITED) {
                            LoadHtmlIntoWebView();
                        }
                        return S_OK;
                    });
                webview_->add_ProcessFailed(pf_handler, &process_failed_token_);
                pf_handler->Release();

                webview_ready_ = true;
                navigation_completed_ = false;
                controller_->put_IsVisible(IsWindowVisible(hwnd_) ? TRUE : FALSE);
                ResizeWebView();
                LoadHtmlIntoWebView();
                return S_OK;
            });

        const HRESULT ctrl_hr = env_->CreateCoreWebView2Controller(hwnd_, ctrl_handler);
        ctrl_handler->Release();
        if (FAILED(ctrl_hr)) {
            ShowWebViewInitError(ctrl_hr);
        }
        return S_OK;
    });

    const HRESULT init_hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data.c_str(), nullptr, env_handler);
    env_handler->Release();
    if (FAILED(init_hr)) {
        ShowWebViewInitError(init_hr);
    }
}

void SettingsWindow::LoadHtmlIntoWebView() {
    if (!webview_) return;
    navigation_completed_ = false;
    std::error_code ec;
    const bool html_exists = std::filesystem::is_regular_file(html_path_, ec) && !ec;
    if (html_exists && virtual_host_mapped_) {
        const std::wstring entry = html_path_.filename().wstring();
        const std::wstring url = L"https://" + std::wstring(kUiVirtualHost) + L"/" +
                                 (entry.empty() ? L"index.html" : entry);
        if (SUCCEEDED(webview_->Navigate(url.c_str()))) {
            return;
        }
    }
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

void SettingsWindow::FlushPendingJson() {
    if (!webview_ready_ || !navigation_completed_ || !webview_ || pending_json_queue_.empty()) return;
    std::vector<std::string> batch;
    batch.swap(pending_json_queue_);
    for (const auto& payload : batch) {
        const std::wstring w = Utf8ToWide(payload);
        webview_->PostWebMessageAsJson(w.c_str());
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

void SettingsWindow::SuspendWebView() {
    if (!webview_ || !webview_ready_ || !navigation_completed_) return;
    if (hwnd_ && IsWindowVisible(hwnd_)) return;

    Microsoft::WRL::ComPtr<ICoreWebView2_19> webview19;
    if (SUCCEEDED(webview_.As(&webview19)) && webview19) {
        webview19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW);
    }

    Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
    if (SUCCEEDED(webview_.As(&webview3)) && webview3 && !webview_suspended_) {
        auto alive = alive_;
        auto* handler = new TrySuspendCompletedHandler(
            [this, alive](HRESULT hr, BOOL ok) -> HRESULT {
                if (!alive->load(std::memory_order_acquire)) return S_OK;
                if (SUCCEEDED(hr) && ok) {
                    if (hwnd_ && IsWindowVisible(hwnd_)) {
                        // Window became visible while TrySuspend was in flight; resume immediately.
                        ResumeWebView();
                    } else {
                        webview_suspended_ = true;
                    }
                }
                return S_OK;
            });
        webview3->TrySuspend(handler);
        handler->Release();
    }
}

void SettingsWindow::ResumeWebView() {
    if (!webview_) {
        webview_suspended_ = false;
        return;
    }
    Microsoft::WRL::ComPtr<ICoreWebView2_19> webview19;
    if (SUCCEEDED(webview_.As(&webview19)) && webview19) {
        webview19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_NORMAL);
    }
    Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
    if (SUCCEEDED(webview_.As(&webview3)) && webview3) {
        BOOL is_susp = FALSE;
        if (webview_suspended_ || (SUCCEEDED(webview3->get_IsSuspended(&is_susp)) && is_susp)) {
            webview3->Resume();
        }
    }
    webview_suspended_ = false;
}

void SettingsWindow::ShowAndFocus() {
    if (!hwnd_) return;
    ResumeWebView();
    if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
    else ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    if (controller_) controller_->put_IsVisible(TRUE);
    ResizeWebView();
}

void SettingsWindow::HideToTray() {
    if (controller_) controller_->put_IsVisible(FALSE);
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    SuspendWebView();
}

bool SettingsWindow::IsVisible() const {
    return hwnd_ && IsWindowVisible(hwnd_);
}

void SettingsWindow::PostJsonToUi(const std::string& json_utf8) {
    if (!webview_ready_ || !navigation_completed_ || !webview_) {
        // Queue messages until NavigationCompleted so DOM/JS listeners never miss startup events.
        const bool is_state = IsStateJsonPayload(json_utf8);
        if (is_state && !pending_json_queue_.empty() && IsStateJsonPayload(pending_json_queue_.back())) {
            pending_json_queue_.back() = json_utf8;
            return;
        }
        if (pending_json_queue_.size() >= kMaxPendingJsonQueue) {
            if (is_state) {
                auto it = std::find_if(pending_json_queue_.begin(), pending_json_queue_.end(), IsStateJsonPayload);
                if (it != pending_json_queue_.end()) {
                    pending_json_queue_.erase(it);
                } else {
                    pending_json_queue_.erase(pending_json_queue_.begin());
                }
            } else {
                pending_json_queue_.erase(pending_json_queue_.begin());
            }
        }
        pending_json_queue_.push_back(json_utf8);
        return;
    }
    const std::wstring w = Utf8ToWide(json_utf8);
    webview_->PostWebMessageAsJson(w.c_str());
}

void SettingsWindow::Shutdown() {
    if (alive_) alive_->store(false, std::memory_order_release);
    pending_json_queue_.clear();
    if (webview_) {
        if (web_msg_token_.value != 0) {
            webview_->remove_WebMessageReceived(web_msg_token_);
            web_msg_token_.value = 0;
        }
        if (nav_starting_token_.value != 0) {
            webview_->remove_NavigationStarting(nav_starting_token_);
            nav_starting_token_.value = 0;
        }
        if (nav_completed_token_.value != 0) {
            webview_->remove_NavigationCompleted(nav_completed_token_);
            nav_completed_token_.value = 0;
        }
        if (process_failed_token_.value != 0) {
            webview_->remove_ProcessFailed(process_failed_token_);
            process_failed_token_.value = 0;
        }
    }
    if (controller_) {
        controller_->Close();
        controller_.Reset();
    }
    webview_.Reset();
    env_.Reset();
    webview_ready_ = false;
    navigation_completed_ = false;
    webview_suspended_ = false;
    virtual_host_mapped_ = false;
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (class_registered_ && hinst_) {
        UnregisterClassW(kSettingsWndClass, hinst_);
        class_registered_ = false;
    }
    if (bg_brush_) {
        DeleteObject(bg_brush_);
        bg_brush_ = nullptr;
    }
}

}  // namespace hd2
