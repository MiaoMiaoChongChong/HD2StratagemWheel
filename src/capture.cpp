#include "capture.hpp"

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <roapi.h>
#include <windows.graphics.capture.h>
#include <Windows.Graphics.Capture.Interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <wrl/event.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace hd2 {

using Microsoft::WRL::ComPtr;
namespace WgcAbi = ABI::Windows::Graphics::Capture;
namespace DirectXAbi = ABI::Windows::Graphics::DirectX;
namespace Direct3D11Abi = ABI::Windows::Graphics::DirectX::Direct3D11;

namespace {

std::string HrHex(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(hr));
    return std::string(buf);
}

void CloseWinRtObject(IInspectable* obj) {
    if (!obj) return;
    ComPtr<ABI::Windows::Foundation::IClosable> closable;
    if (SUCCEEDED(obj->QueryInterface(IID_PPV_ARGS(&closable))) && closable) {
        closable->Close();
    }
}

using CreateDirect3D11DeviceFromDXGIDeviceFn = HRESULT(STDAPICALLTYPE*)(IDXGIDevice*, IInspectable**);

CreateDirect3D11DeviceFromDXGIDeviceFn ResolveCreateDirect3D11DeviceFn() {
    HMODULE d3d11_mod = GetModuleHandleW(L"d3d11.dll");
    if (!d3d11_mod) {
        d3d11_mod = LoadLibraryW(L"d3d11.dll");
    }
    if (!d3d11_mod) return nullptr;
    return reinterpret_cast<CreateDirect3D11DeviceFromDXGIDeviceFn>(
        GetProcAddress(d3d11_mod, "CreateDirect3D11DeviceFromDXGIDevice"));
}

bool IsWgcCaptureSupported() {
    Microsoft::WRL::Wrappers::HStringReference cls_name(
        RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureSession);
    ComPtr<WgcAbi::IGraphicsCaptureSessionStatics> statics;
    if (FAILED(RoGetActivationFactory(cls_name.Get(), IID_PPV_ARGS(&statics))) || !statics) {
        return false;
    }
    boolean supported = FALSE;
    return SUCCEEDED(statics->IsSupported(&supported)) && supported != FALSE;
}

// Shared callback state owned via shared_ptr so an in-flight WinRT FrameArrived callback
// can never touch destroyed memory even if ReleaseCaptureSession() runs concurrently.
struct WgcFrameBridge {
    std::mutex mtx;
    std::condition_variable cv;
    std::condition_variable callbacks_cv;
    std::atomic<bool> alive{true};
    std::atomic<bool> want_frame{false};
    std::atomic<bool> item_closed{false};
    int active_callbacks = 0;
    ComPtr<WgcAbi::IDirect3D11CaptureFrame> pending_frame;

    void ClearPendingLocked() {
        if (pending_frame) {
            CloseWinRtObject(pending_frame.Get());
            pending_frame.Reset();
        }
    }
};

using WgcFrameArrivedHandler = ABI::Windows::Foundation::ITypedEventHandler<
    WgcAbi::Direct3D11CaptureFramePool*,
    IInspectable*>;

using WgcItemClosedHandler = ABI::Windows::Foundation::ITypedEventHandler<
    WgcAbi::GraphicsCaptureItem*,
    IInspectable*>;

}  // namespace

struct FastScreenCapturer::WgcState {
    HMONITOR current_monitor = nullptr;
    std::wstring current_monitor_device;
    RECT monitor_rect{};
    bool monitor_is_hdr = false;
    float sdr_white_nits = 240.0f;
    uint64_t last_meta_query_ms = 0;
    uint64_t next_init_retry_ms = 0;
    int consecutive_timeouts = 0;
    int pool_w = 0;
    int pool_h = 0;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> staging_tex;
    int staging_w = 0;
    int staging_h = 0;
    DXGI_FORMAT staging_fmt = DXGI_FORMAT_UNKNOWN;

    ComPtr<Direct3D11Abi::IDirect3DDevice> winrt_device;
    ComPtr<WgcAbi::IGraphicsCaptureItem> item;
    ComPtr<WgcAbi::IDirect3D11CaptureFramePool> frame_pool;
    ComPtr<WgcAbi::IGraphicsCaptureSession> session;
    EventRegistrationToken frame_arrived_token{};
    bool has_frame_arrived_token = false;
    EventRegistrationToken item_closed_token{};
    bool has_item_closed_token = false;
    std::shared_ptr<WgcFrameBridge> bridge;
};

FastScreenCapturer::FastScreenCapturer() : wgc_(std::make_unique<WgcState>()) {
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_PPV_ARGS(&wic_factory_));
}

FastScreenCapturer::~FastScreenCapturer() {
    ReleaseCaptureSession();
    ReleaseGdiCache();
}

void FastScreenCapturer::ReleaseGdiCache() {
    if (gdi_mem_dc_) {
        if (gdi_old_bmp_) {
            SelectObject(gdi_mem_dc_, gdi_old_bmp_);
            gdi_old_bmp_ = nullptr;
        }
        if (gdi_dib_) {
            DeleteObject(gdi_dib_);
            gdi_dib_ = nullptr;
        }
        DeleteDC(gdi_mem_dc_);
        gdi_mem_dc_ = nullptr;
    }
    gdi_bits_ = nullptr;
    gdi_w_ = 0;
    gdi_h_ = 0;
}

bool FastScreenCapturer::EnsureGdiBuffer(HDC screen_dc, int w, int h) {
    if (gdi_mem_dc_ && gdi_dib_ && gdi_bits_ && gdi_w_ == w && gdi_h_ == h) return true;
    ReleaseGdiCache();

    gdi_mem_dc_ = CreateCompatibleDC(screen_dc);
    if (!gdi_mem_dc_) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    gdi_dib_ = CreateDIBSection(gdi_mem_dc_, &bmi, DIB_RGB_COLORS, &gdi_bits_, nullptr, 0);
    if (!gdi_dib_ || !gdi_bits_) {
        ReleaseGdiCache();
        return false;
    }
    gdi_old_bmp_ = SelectObject(gdi_mem_dc_, gdi_dib_);
    gdi_w_ = w;
    gdi_h_ = h;
    return true;
}

void FastScreenCapturer::ReleaseCaptureSession() {
    if (!wgc_) return;
    if (wgc_->bridge) {
        {
            std::lock_guard<std::mutex> lk(wgc_->bridge->mtx);
            wgc_->bridge->alive.store(false, std::memory_order_release);
            wgc_->bridge->want_frame.store(false, std::memory_order_release);
        }
        wgc_->bridge->cv.notify_all();
    }
    // Close session first so DWM stops enqueueing new frames before removing handlers / closing pool.
    if (wgc_->session) {
        CloseWinRtObject(wgc_->session.Get());
        wgc_->session.Reset();
    }
    if (wgc_->item && wgc_->has_item_closed_token) {
        wgc_->item->remove_Closed(wgc_->item_closed_token);
        wgc_->has_item_closed_token = false;
        wgc_->item_closed_token = {};
    }
    if (wgc_->frame_pool && wgc_->has_frame_arrived_token) {
        wgc_->frame_pool->remove_FrameArrived(wgc_->frame_arrived_token);
        wgc_->has_frame_arrived_token = false;
        wgc_->frame_arrived_token = {};
    }
    // Wait briefly for any already-executing WinRT FrameArrived callback to unwind BEFORE closing
    // the owning frame_pool and WinRT Direct3D device (safe: session is already closed & unsubscribed).
    if (wgc_->bridge) {
        std::unique_lock<std::mutex> lk(wgc_->bridge->mtx);
        wgc_->bridge->callbacks_cv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
            return wgc_->bridge->active_callbacks <= 0;
        });
        wgc_->bridge->ClearPendingLocked();
    }
    if (wgc_->frame_pool) {
        CloseWinRtObject(wgc_->frame_pool.Get());
        wgc_->frame_pool.Reset();
    }
    wgc_->bridge.reset();
    wgc_->item.Reset();
    if (wgc_->winrt_device) {
        CloseWinRtObject(wgc_->winrt_device.Get());
        wgc_->winrt_device.Reset();
    }
    wgc_->staging_tex.Reset();
    wgc_->staging_w = 0;
    wgc_->staging_h = 0;
    wgc_->staging_fmt = DXGI_FORMAT_UNKNOWN;
    wgc_->context.Reset();
    wgc_->device.Reset();
    wgc_->current_monitor = nullptr;
    wgc_->current_monitor_device.clear();
    wgc_->monitor_is_hdr = false;
    wgc_->last_meta_query_ms = 0;
    wgc_->consecutive_timeouts = 0;
    wgc_->pool_w = 0;
    wgc_->pool_h = 0;
}

void FastScreenCapturer::RebuildFp16Lut(float sdr_white_nits) {
    if (fp16_to_srgb_lut_.size() == 65536u && std::fabs(lut_built_for_nits_ - sdr_white_nits) < 1.0f) return;
    fp16_to_srgb_lut_.resize(65536u);
    for (uint32_t i = 0; i < 65536u; ++i) {
        fp16_to_srgb_lut_[i] = ScRgbLinearToSrgb8(HalfToFloat(static_cast<uint16_t>(i)), sdr_white_nits);
    }
    lut_built_for_nits_ = sdr_white_nits;
}

RECT FastScreenCapturer::ResolveTargetCaptureRect(HWND target_wnd, const RECT& monitor_rect) {
    if (!target_wnd || !IsWindow(target_wnd) || IsIconic(target_wnd)) {
        return monitor_rect;
    }
    RECT client_rc{};
    if (!GetClientRect(target_wnd, &client_rc)) {
        return monitor_rect;
    }
    const int cw = static_cast<int>(client_rc.right - client_rc.left);
    const int ch = static_cast<int>(client_rc.bottom - client_rc.top);
    if (cw < 320 || ch < 240) {
        return monitor_rect;
    }
    POINT tl{client_rc.left, client_rc.top};
    POINT br{client_rc.right, client_rc.bottom};
    if (!ClientToScreen(target_wnd, &tl) || !ClientToScreen(target_wnd, &br)) {
        return monitor_rect;
    }
    RECT client_scr{tl.x, tl.y, br.x, br.y};
    RECT inter{};
    if (!IntersectRect(&inter, &client_scr, &monitor_rect)) {
        return monitor_rect;
    }
    if ((inter.right - inter.left) < 320 || (inter.bottom - inter.top) < 240) {
        return monitor_rect;
    }
    return inter;
}

float FastScreenCapturer::QuerySdrWhiteLevelNits(const std::wstring& gdi_device_name) const {
    UINT32 num_paths = 0, num_modes = 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &num_paths, &num_modes) != ERROR_SUCCESS ||
            num_paths == 0) {
            return 240.0f;
        }
        paths.resize(num_paths);
        modes.resize(num_modes);
        const LONG rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &num_paths, paths.data(),
                                           &num_modes, modes.data(), nullptr);
        if (rc == ERROR_SUCCESS) {
            paths.resize(num_paths);
            break;
        }
        if (rc != ERROR_INSUFFICIENT_BUFFER || attempt == 2) {
            return 240.0f;
        }
    }

    float fallback_nits = 0.0f;
    for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
        src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src_name.header.size = sizeof(src_name);
        src_name.header.adapterId = path.sourceInfo.adapterId;
        src_name.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) continue;
        if (gdi_device_name != src_name.viewGdiDeviceName) continue;

        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = path.targetInfo.adapterId;
        white.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS || white.SDRWhiteLevel == 0) {
            continue;
        }
        const float nits = std::clamp(static_cast<float>(white.SDRWhiteLevel) * 80.0f / 1000.0f,
                                      80.0f, 600.0f);

        // If displays are cloned onto the same GDI source, prefer the target with HDR enabled.
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO adv{};
        adv.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        adv.header.size = sizeof(adv);
        adv.header.adapterId = path.targetInfo.adapterId;
        adv.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&adv.header) == ERROR_SUCCESS && adv.advancedColorEnabled) {
            return nits;
        }
        if (fallback_nits <= 0.0f) {
            fallback_nits = nits;
        }
    }
    return (fallback_nits > 0.0f) ? fallback_nits : 240.0f;
}

bool FastScreenCapturer::QueryMonitorHdrMetadata(HMONITOR monitor,
                                                 RECT& out_rect,
                                                 std::wstring& out_device_name,
                                                 bool& out_is_hdr,
                                                 std::string& err_out) {
    out_is_hdr = false;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(monitor, &mi)) {
        err_out = "GetMonitorInfoW failed";
        return false;
    }
    out_rect = mi.rcMonitor;
    out_device_name = mi.szDevice;

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        err_out = "CreateDXGIFactory1 failed: " + HrHex(hr);
        return false;
    }

    for (UINT a = 0;; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
                ComPtr<IDXGIOutput6> output6;
                if (SUCCEEDED(output.As(&output6)) && output6) {
                    DXGI_OUTPUT_DESC1 desc1{};
                    if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                        out_is_hdr =
                            (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) ||
                            (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020) ||
                            (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
                    }
                }
                return true;
            }
        }
    }
    err_out = "Failed to match HMONITOR to DXGI output";
    return false;
}

bool FastScreenCapturer::EnsureWgcForWindow(HWND target_wnd,
                                            std::string& err_out,
                                            bool* out_just_initialized) {
    if (out_just_initialized) *out_just_initialized = false;
    if (!wgc_) {
        err_out = "WGC state unavailable";
        return false;
    }
    HMONITOR mon = (target_wnd && IsWindow(target_wnd))
                       ? MonitorFromWindow(target_wnd, MONITOR_DEFAULTTONEAREST)
                       : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!mon) {
        err_out = "MonitorFromWindow failed";
        return false;
    }

    // Immediately tear down a dead WGC session (GPU TDR/device-removed or OS Closed event)
    // so metadata is re-queried and the session cleanly recreates on this very call.
    if (wgc_->session) {
        const bool item_closed = wgc_->bridge && wgc_->bridge->item_closed.load(std::memory_order_acquire);
        const bool dev_removed = wgc_->device && FAILED(wgc_->device->GetDeviceRemovedReason());
        if (item_closed || dev_removed) {
            ReleaseCaptureSession();
        }
    }

    const uint64_t now_ms = GetTickCount64();
    const bool same_mon = (wgc_->current_monitor == mon);
    const bool meta_stale = !same_mon || wgc_->last_meta_query_ms == 0 ||
                            now_ms < wgc_->last_meta_query_ms ||
                            (now_ms - wgc_->last_meta_query_ms) >= 10000ULL;

    if (meta_stale) {
        RECT mrect{};
        std::wstring mdev;
        bool is_hdr = false;
        if (!QueryMonitorHdrMetadata(mon, mrect, mdev, is_hdr, err_out)) {
            return false;
        }
        const bool rect_changed = same_mon &&
                                  (mrect.left != wgc_->monitor_rect.left ||
                                   mrect.top != wgc_->monitor_rect.top ||
                                   mrect.right != wgc_->monitor_rect.right ||
                                   mrect.bottom != wgc_->monitor_rect.bottom);
        wgc_->last_meta_query_ms = now_ms;
        wgc_->sdr_white_nits = QuerySdrWhiteLevelNits(mdev);

        // If Windows HDR is currently OFF on this display, stay on zero-GPU GDI without
        // creating an unnecessary D3D11/WGC session or risking SDR/FP16 gamma mismatch.
        if (!is_hdr) {
            if (wgc_->session) {
                ReleaseCaptureSession();
            }
            wgc_->current_monitor = mon;
            wgc_->current_monitor_device = std::move(mdev);
            wgc_->monitor_rect = mrect;
            wgc_->monitor_is_hdr = false;
            wgc_->last_meta_query_ms = now_ms;
            err_out = "SDR display active (using GDI)";
            return false;
        }

        if (wgc_->session && same_mon && !rect_changed) {
            wgc_->monitor_is_hdr = true;
            return true;
        }
    } else {
        if (!wgc_->monitor_is_hdr) {
            err_out = "SDR display active (using GDI)";
            return false;
        }
        if (wgc_->session && same_mon) {
            return true;
        }
    }

    if (now_ms < wgc_->next_init_retry_ms) {
        err_out = "WGC init backoff";
        return false;
    }

    if (!InitWgcForMonitor(mon, err_out)) {
        wgc_->next_init_retry_ms = now_ms + 5000ULL;
        return false;
    }
    wgc_->next_init_retry_ms = 0;
    if (out_just_initialized) *out_just_initialized = true;
    return true;
}

bool FastScreenCapturer::InitWgcForMonitor(HMONITOR monitor, std::string& err_out) {
    ReleaseCaptureSession();

    if (!IsWgcCaptureSupported()) {
        err_out = "Windows Graphics Capture unsupported on this OS";
        return false;
    }

    const auto create_winrt_device_fn = ResolveCreateDirect3D11DeviceFn();
    if (!create_winrt_device_fn) {
        err_out = "CreateDirect3D11DeviceFromDXGIDevice unavailable";
        return false;
    }

    RECT mrect{};
    std::wstring mdev;
    bool is_hdr = false;
    if (!QueryMonitorHdrMetadata(monitor, mrect, mdev, is_hdr, err_out)) {
        return false;
    }
    if (!is_hdr) {
        wgc_->current_monitor = monitor;
        wgc_->current_monitor_device = std::move(mdev);
        wgc_->monitor_rect = mrect;
        wgc_->monitor_is_hdr = false;
        wgc_->last_meta_query_ms = GetTickCount64();
        err_out = "SDR display active (using GDI)";
        return false;
    }

    // Match the exact GPU adapter driving this monitor so WGC stays on the native local GPU.
    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        err_out = "CreateDXGIFactory1 failed: " + HrHex(hr);
        return false;
    }
    ComPtr<IDXGIAdapter1> matched_adapter;
    for (UINT a = 0;; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
                matched_adapter = adapter;
                break;
            }
        }
        if (matched_adapter) break;
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL actual{};
    hr = D3D11CreateDevice(
        matched_adapter ? matched_adapter.Get() : nullptr,
        matched_adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels,
        _countof(levels),
        D3D11_SDK_VERSION,
        &wgc_->device,
        &actual,
        &wgc_->context);
    if (FAILED(hr)) {
        err_out = "D3D11CreateDevice failed: " + HrHex(hr);
        ReleaseCaptureSession();
        return false;
    }

    // Enable D3D11 thread safety because WGC CreateFreeThreaded delivers frames on a WinRT thread pool.
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(wgc_->device.As(&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    ComPtr<IDXGIDevice> dxgi_device;
    hr = wgc_->device.As(&dxgi_device);
    if (FAILED(hr) || !dxgi_device) {
        err_out = "IDXGIDevice query failed: " + HrHex(hr);
        ReleaseCaptureSession();
        return false;
    }

    ComPtr<IInspectable> winrt_dev_insp;
    hr = create_winrt_device_fn(dxgi_device.Get(), &winrt_dev_insp);
    if (FAILED(hr) || !winrt_dev_insp || FAILED(winrt_dev_insp.As(&wgc_->winrt_device)) || !wgc_->winrt_device) {
        CloseWinRtObject(winrt_dev_insp.Get());
        err_out = "CreateDirect3D11DeviceFromDXGIDevice failed: " + HrHex(hr);
        ReleaseCaptureSession();
        return false;
    }

    // Create GraphicsCaptureItem for the target monitor via IGraphicsCaptureItemInterop.
    {
        Microsoft::WRL::Wrappers::HStringReference item_cls(
            RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem);
        ComPtr<IGraphicsCaptureItemInterop> interop;
        hr = RoGetActivationFactory(item_cls.Get(), IID_PPV_ARGS(&interop));
        if (FAILED(hr) || !interop) {
            err_out = "IGraphicsCaptureItemInterop factory failed: " + HrHex(hr);
            ReleaseCaptureSession();
            return false;
        }
        hr = interop->CreateForMonitor(monitor, IID_PPV_ARGS(&wgc_->item));
        if (FAILED(hr) || !wgc_->item) {
            err_out = "WGC CreateForMonitor failed: " + HrHex(hr);
            ReleaseCaptureSession();
            return false;
        }
    }

    ABI::Windows::Graphics::SizeInt32 item_size{};
    hr = wgc_->item->get_Size(&item_size);
    if (FAILED(hr) || item_size.Width <= 0 || item_size.Height <= 0) {
        item_size.Width = std::max(1, static_cast<int>(mrect.right - mrect.left));
        item_size.Height = std::max(1, static_cast<int>(mrect.bottom - mrect.top));
    }

    // Create free-threaded 16-bit floating-point (scRGB HDR) frame pool with 2 buffers.
    {
        Microsoft::WRL::Wrappers::HStringReference pool_cls(
            RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool);
        ComPtr<WgcAbi::IDirect3D11CaptureFramePoolStatics2> pool_statics2;
        hr = RoGetActivationFactory(pool_cls.Get(), IID_PPV_ARGS(&pool_statics2));
        if (FAILED(hr) || !pool_statics2) {
            err_out = "IDirect3D11CaptureFramePoolStatics2 failed: " + HrHex(hr);
            ReleaseCaptureSession();
            return false;
        }
        hr = pool_statics2->CreateFreeThreaded(
            wgc_->winrt_device.Get(),
            DirectXAbi::DirectXPixelFormat_R16G16B16A16Float,
            2,
            item_size,
            &wgc_->frame_pool);
        if (FAILED(hr) || !wgc_->frame_pool) {
            err_out = "WGC CreateFreeThreaded(FP16) failed: " + HrHex(hr);
            ReleaseCaptureSession();
            return false;
        }
    }

    wgc_->bridge = std::make_shared<WgcFrameBridge>();
    auto bridge = wgc_->bridge;

    // Observe item Closed events (HDR toggle, display topology reset, exclusive-fullscreen takeover)
    // so dead capture sessions wake immediately and rebuild cleanly instead of timing out forever.
    auto closed_handler = Microsoft::WRL::Callback<
        Microsoft::WRL::Implements<
            Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
            WgcItemClosedHandler,
            Microsoft::WRL::FtmBase>>(
        [bridge](WgcAbi::IGraphicsCaptureItem*, IInspectable*) -> HRESULT {
            {
                std::lock_guard<std::mutex> lk(bridge->mtx);
                bridge->item_closed.store(true, std::memory_order_release);
            }
            bridge->cv.notify_all();
            return S_OK;
        });
    if (SUCCEEDED(wgc_->item->add_Closed(closed_handler.Get(), &wgc_->item_closed_token))) {
        wgc_->has_item_closed_token = true;
    }

    // Free-threaded handler:
    // - While idle (want_frame == false): drain & close immediately (<5us, zero GPU copies, zero held buffers).
    // - While capturing (want_frame == true): drain to the newest frame, hand off to worker, wake CV immediately.
    auto handler = Microsoft::WRL::Callback<
        Microsoft::WRL::Implements<
            Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
            WgcFrameArrivedHandler,
            Microsoft::WRL::FtmBase>>(
        [bridge](WgcAbi::IDirect3D11CaptureFramePool* sender, IInspectable*) -> HRESULT {
            if (!sender) return S_OK;
            struct CallbackScope {
                std::shared_ptr<WgcFrameBridge> b;
                explicit CallbackScope(std::shared_ptr<WgcFrameBridge> br) : b(std::move(br)) {
                    std::lock_guard<std::mutex> lk(b->mtx);
                    ++b->active_callbacks;
                }
                ~CallbackScope() {
                    bool notify = false;
                    {
                        std::lock_guard<std::mutex> lk(b->mtx);
                        if (--b->active_callbacks <= 0 && !b->alive.load(std::memory_order_acquire)) {
                            notify = true;
                        }
                    }
                    if (notify) b->callbacks_cv.notify_all();
                }
            } cb_scope(bridge);

            if (!bridge->alive.load(std::memory_order_acquire)) {
                ComPtr<WgcAbi::IDirect3D11CaptureFrame> f;
                while (SUCCEEDED(sender->TryGetNextFrame(&f)) && f) {
                    CloseWinRtObject(f.Get());
                    f.Reset();
                }
                return S_OK;
            }

            if (!bridge->want_frame.load(std::memory_order_acquire)) {
                ComPtr<WgcAbi::IDirect3D11CaptureFrame> f;
                while (SUCCEEDED(sender->TryGetNextFrame(&f)) && f) {
                    CloseWinRtObject(f.Get());
                    f.Reset();
                }
                return S_OK;
            }

            ComPtr<WgcAbi::IDirect3D11CaptureFrame> latest;
            for (;;) {
                ComPtr<WgcAbi::IDirect3D11CaptureFrame> next;
                if (FAILED(sender->TryGetNextFrame(&next)) || !next) break;
                if (latest) {
                    CloseWinRtObject(latest.Get());
                }
                latest = std::move(next);
            }
            if (!latest) return S_OK;

            {
                std::lock_guard<std::mutex> lk(bridge->mtx);
                if (!bridge->alive.load(std::memory_order_acquire) ||
                    !bridge->want_frame.load(std::memory_order_acquire)) {
                    CloseWinRtObject(latest.Get());
                    return S_OK;
                }
                bridge->ClearPendingLocked();
                bridge->pending_frame = std::move(latest);
                bridge->want_frame.store(false, std::memory_order_release);
            }
            bridge->cv.notify_one();
            return S_OK;
        });

    hr = wgc_->frame_pool->add_FrameArrived(handler.Get(), &wgc_->frame_arrived_token);
    if (FAILED(hr)) {
        err_out = "WGC add_FrameArrived failed: " + HrHex(hr);
        ReleaseCaptureSession();
        return false;
    }
    wgc_->has_frame_arrived_token = true;

    hr = wgc_->frame_pool->CreateCaptureSession(wgc_->item.Get(), &wgc_->session);
    if (FAILED(hr) || !wgc_->session) {
        err_out = "WGC CreateCaptureSession failed: " + HrHex(hr);
        ReleaseCaptureSession();
        return false;
    }

    // Best-effort session hardening (gracefully skipped on older Windows 10 builds):
    // 1. Hide cursor so it never covers stratagem arrows.
    ComPtr<WgcAbi::IGraphicsCaptureSession2> session2;
    if (SUCCEEDED(wgc_->session.As(&session2)) && session2) {
        session2->put_IsCursorCaptureEnabled(FALSE);
    }
    // 2. Hide yellow capture border (Windows 11 / Win10 21H1+).
    ComPtr<WgcAbi::IGraphicsCaptureSession3> session3;
    if (SUCCEEDED(wgc_->session.As(&session3)) && session3) {
        session3->put_IsBorderRequired(FALSE);
    }
    // 3. Throttle DWM background capture rate to ~30 Hz (33ms) on Win11 24H2+ so idle overhead stays tiny
    //    while still delivering a fresh post-Ctrl frame within <= 33ms on demand.
    ComPtr<WgcAbi::IGraphicsCaptureSession5> session5;
    if (SUCCEEDED(wgc_->session.As(&session5)) && session5) {
        ABI::Windows::Foundation::TimeSpan min_interval{};
        min_interval.Duration = 330000LL;  // 33ms in 100ns ticks
        session5->put_MinUpdateInterval(min_interval);
    }

    hr = wgc_->session->StartCapture();
    if (FAILED(hr)) {
        err_out = "WGC StartCapture failed: " + HrHex(hr);
        ReleaseCaptureSession();
        return false;
    }

    wgc_->current_monitor = monitor;
    wgc_->current_monitor_device = std::move(mdev);
    wgc_->monitor_rect = mrect;
    wgc_->monitor_is_hdr = true;
    wgc_->sdr_white_nits = QuerySdrWhiteLevelNits(wgc_->current_monitor_device);
    wgc_->last_meta_query_ms = GetTickCount64();
    wgc_->pool_w = item_size.Width;
    wgc_->pool_h = item_size.Height;
    return true;
}

bool FastScreenCapturer::EnsureStaging(int w, int h, unsigned int dxgi_fmt, std::string& err_out) {
    const DXGI_FORMAT fmt = static_cast<DXGI_FORMAT>(dxgi_fmt);
    if (wgc_->staging_tex && wgc_->staging_w == w && wgc_->staging_h == h && wgc_->staging_fmt == fmt) {
        return true;
    }
    wgc_->staging_tex.Reset();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    HRESULT hr = wgc_->device->CreateTexture2D(&td, nullptr, &wgc_->staging_tex);
    if (FAILED(hr)) {
        err_out = "CreateTexture2D staging failed: " + HrHex(hr);
        return false;
    }
    wgc_->staging_w = w;
    wgc_->staging_h = h;
    wgc_->staging_fmt = fmt;
    return true;
}

bool FastScreenCapturer::HasWgcSession() const noexcept {
    return wgc_ && wgc_->session;
}

bool FastScreenCapturer::PrepareHudCapture(HWND target_wnd, float width_ratio, float height_ratio) {
    std::string error;
    if (!EnsureWgcForWindow(target_wnd, error)) return false;
    RebuildFp16Lut(wgc_->sdr_white_nits);
    const RECT base = ResolveTargetCaptureRect(target_wnd, wgc_->monitor_rect);
    const int width = std::max<int>(1, base.right - base.left);
    const int height = std::max<int>(1, base.bottom - base.top);
    const int w = std::clamp(static_cast<int>(width * width_ratio), std::min(64, width), width);
    const int h = std::clamp(static_cast<int>(height * height_ratio), std::min(64, height), height);
    return EnsureStaging(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, error);
}

CaptureFrameResult FastScreenCapturer::CaptureRectWgc(HWND target_wnd,
                                                      float w_ratio,
                                                      float h_ratio,
                                                      UINT timeout_ms) {
    CaptureFrameResult res{};
    res.used_hdr = true;

    std::string err;
    bool just_initialized = false;
    const auto setup_start = std::chrono::steady_clock::now();
    const bool ready = EnsureWgcForWindow(target_wnd, err, &just_initialized);
    res.setup_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - setup_start).count();
    if (!ready) {
        res.error = err;
        return res;
    }

    const UINT effective_timeout_ms = just_initialized ? std::max<UINT>(timeout_ms, 150u) : timeout_ms;
    auto acquire_fresh_frame = [&](UINT wait_ms, ComPtr<WgcAbi::IDirect3D11CaptureFrame>& out_frame) -> bool {
        out_frame.Reset();
        auto bridge = wgc_->bridge;
        if (!bridge) return false;
        std::unique_lock<std::mutex> lk(bridge->mtx);
        bridge->ClearPendingLocked();
        bridge->want_frame.store(true, std::memory_order_release);
        const bool got = bridge->cv.wait_for(
            lk, std::chrono::milliseconds(wait_ms), [&]() {
                return bridge->pending_frame != nullptr ||
                       !bridge->alive.load(std::memory_order_acquire) ||
                       bridge->item_closed.load(std::memory_order_acquire);
            });
        bridge->want_frame.store(false, std::memory_order_release);
        if (got && bridge->pending_frame && !bridge->item_closed.load(std::memory_order_acquire)) {
            out_frame = std::move(bridge->pending_frame);
            return true;
        }
        bridge->ClearPendingLocked();
        return false;
    };

    ComPtr<WgcAbi::IDirect3D11CaptureFrame> frame;
    if (!acquire_fresh_frame(effective_timeout_ms, frame)) {
        const bool item_closed = wgc_->bridge && wgc_->bridge->item_closed.load(std::memory_order_acquire);
        const bool dev_removed = wgc_->device && FAILED(wgc_->device->GetDeviceRemovedReason());
        if (item_closed || dev_removed) {
            ReleaseCaptureSession();
            res.error = item_closed ? "WGC capture item closed" : "WGC D3D11 device removed";
        } else {
            ++wgc_->consecutive_timeouts;
            if (wgc_->consecutive_timeouts >= 3) {
                ReleaseCaptureSession();
                wgc_->next_init_retry_ms = GetTickCount64() + 5000ULL;
                res.error = "WGC frame wait timeout (session reset after 3 consecutive timeouts)";
            } else {
                res.error = "WGC frame wait timeout";
            }
        }
        return res;
    }
    wgc_->consecutive_timeouts = 0;

    // Handle mid-game resolution changes cleanly by recreating the frame pool to match ContentSize.
    ABI::Windows::Graphics::SizeInt32 content_size{};
    bool has_content_size = SUCCEEDED(frame->get_ContentSize(&content_size)) &&
                            content_size.Width > 0 && content_size.Height > 0;
    if (has_content_size &&
        (content_size.Width != wgc_->pool_w || content_size.Height != wgc_->pool_h)) {
        CloseWinRtObject(frame.Get());
        frame.Reset();
        const HRESULT hr_re = wgc_->frame_pool->Recreate(
            wgc_->winrt_device.Get(),
            DirectXAbi::DirectXPixelFormat_R16G16B16A16Float,
            2,
            content_size);
        if (FAILED(hr_re)) {
            ReleaseCaptureSession();
            res.error = "WGC Recreate failed: " + HrHex(hr_re);
            return res;
        }
        wgc_->pool_w = content_size.Width;
        wgc_->pool_h = content_size.Height;
        // Refresh cached monitor_rect immediately so crop coordinates and full_width/full_height
        // match the new display resolution without waiting up to 10s for meta_stale.
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (wgc_->current_monitor && GetMonitorInfoW(wgc_->current_monitor, &mi)) {
            wgc_->monitor_rect = mi.rcMonitor;
        } else {
            wgc_->monitor_rect.right = wgc_->monitor_rect.left + content_size.Width;
            wgc_->monitor_rect.bottom = wgc_->monitor_rect.top + content_size.Height;
        }
        wgc_->last_meta_query_ms = 0;

        const UINT post_resize_wait_ms = std::max<UINT>(timeout_ms, 150u);
        if (!acquire_fresh_frame(post_resize_wait_ms, frame)) {
            if ((wgc_->bridge && wgc_->bridge->item_closed.load(std::memory_order_acquire)) ||
                (wgc_->device && FAILED(wgc_->device->GetDeviceRemovedReason()))) {
                ReleaseCaptureSession();
            }
            res.error = "WGC post-resize frame timeout";
            return res;
        }
        has_content_size = SUCCEEDED(frame->get_ContentSize(&content_size)) &&
                           content_size.Width > 0 && content_size.Height > 0;
    }

    ComPtr<Direct3D11Abi::IDirect3DSurface> surface;
    HRESULT hr = frame->get_Surface(&surface);
    if (FAILED(hr) || !surface) {
        CloseWinRtObject(frame.Get());
        frame.Reset();
        if (wgc_->device && FAILED(wgc_->device->GetDeviceRemovedReason())) {
            ReleaseCaptureSession();
        }
        res.error = "WGC get_Surface failed: " + HrHex(hr);
        return res;
    }

    ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
    hr = surface.As(&access);
    if (FAILED(hr) || !access) {
        CloseWinRtObject(surface.Get());
        surface.Reset();
        CloseWinRtObject(frame.Get());
        frame.Reset();
        res.error = "WGC IDirect3DDxgiInterfaceAccess failed: " + HrHex(hr);
        return res;
    }

    ComPtr<ID3D11Texture2D> desktop_tex;
    hr = access->GetInterface(IID_PPV_ARGS(&desktop_tex));
    if (FAILED(hr) || !desktop_tex) {
        access.Reset();
        CloseWinRtObject(surface.Get());
        surface.Reset();
        CloseWinRtObject(frame.Get());
        frame.Reset();
        if (wgc_->device && FAILED(wgc_->device->GetDeviceRemovedReason())) {
            ReleaseCaptureSession();
        }
        res.error = "WGC GetInterface(ID3D11Texture2D) failed: " + HrHex(hr);
        return res;
    }

    D3D11_TEXTURE2D_DESC sd{};
    desktop_tex->GetDesc(&sd);

    const RECT base = ResolveTargetCaptureRect(target_wnd, wgc_->monitor_rect);
    const int base_w = std::max<int>(1, static_cast<int>(base.right - base.left));
    const int base_h = std::max<int>(1, static_cast<int>(base.bottom - base.top));
    res.full_width = base_w;
    res.full_height = base_h;

    const int tex_w = has_content_size
                          ? std::min<int>(static_cast<int>(sd.Width), content_size.Width)
                          : static_cast<int>(sd.Width);
    const int tex_h = has_content_size
                          ? std::min<int>(static_cast<int>(sd.Height), content_size.Height)
                          : static_cast<int>(sd.Height);
    if (tex_w <= 0 || tex_h <= 0) {
        desktop_tex.Reset();
        access.Reset();
        CloseWinRtObject(surface.Get());
        CloseWinRtObject(frame.Get());
        res.error = "Zero WGC texture dimensions";
        return res;
    }

    const int rel_x = std::clamp<int>(static_cast<int>(base.left - wgc_->monitor_rect.left), 0, tex_w - 1);
    const int rel_y = std::clamp<int>(static_cast<int>(base.top - wgc_->monitor_rect.top), 0, tex_h - 1);
    const int max_w = tex_w - rel_x;
    const int max_h = tex_h - rel_y;
    const int w = std::clamp<int>(static_cast<int>(base_w * w_ratio), std::min(64, max_w), max_w);
    const int h = std::clamp<int>(static_cast<int>(base_h * h_ratio), std::min(64, max_h), max_h);

    if (!EnsureStaging(w, h, static_cast<unsigned int>(sd.Format), err)) {
        desktop_tex.Reset();
        access.Reset();
        CloseWinRtObject(surface.Get());
        surface.Reset();
        CloseWinRtObject(frame.Get());
        frame.Reset();
        if (wgc_->device && FAILED(wgc_->device->GetDeviceRemovedReason())) {
            ReleaseCaptureSession();
        }
        res.error = err;
        return res;
    }

    D3D11_BOX box{
        static_cast<UINT>(rel_x), static_cast<UINT>(rel_y), 0u,
        static_cast<UINT>(rel_x + w), static_cast<UINT>(rel_y + h), 1u,
    };
    wgc_->context->CopySubresourceRegion(wgc_->staging_tex.Get(), 0, 0, 0, 0, desktop_tex.Get(), 0, &box);

    // Immediately release & close the WGC frame/surface back to DWM BEFORE calling Map() and CPU tonemapping!
    desktop_tex.Reset();
    access.Reset();
    CloseWinRtObject(surface.Get());
    surface.Reset();
    CloseWinRtObject(frame.Get());
    frame.Reset();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = wgc_->context->Map(wgc_->staging_tex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            ReleaseCaptureSession();
        }
        res.error = "WGC Map staging failed: " + HrHex(hr);
        return res;
    }

    res.image.width = w;
    res.image.height = h;
    res.image.bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);

    const uint8_t* src_base = static_cast<const uint8_t*>(mapped.pData);
    uint8_t* dst_base = res.image.bgra.data();

    if (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        RebuildFp16Lut(wgc_->sdr_white_nits);
        const uint8_t* lut = fp16_to_srgb_lut_.data();
        for (int y = 0; y < h; ++y) {
            const uint16_t* s = reinterpret_cast<const uint16_t*>(src_base + static_cast<size_t>(y) * mapped.RowPitch);
            uint8_t* d = dst_base + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
            for (int x = 0; x < w; ++x) {
                d[x * 4 + 0] = lut[s[x * 4 + 2]];
                d[x * 4 + 1] = lut[s[x * 4 + 1]];
                d[x * 4 + 2] = lut[s[x * 4 + 0]];
                d[x * 4 + 3] = 255;
            }
        }
    } else if (sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        for (int y = 0; y < h; ++y) {
            const uint32_t* s = reinterpret_cast<const uint32_t*>(src_base + static_cast<size_t>(y) * mapped.RowPitch);
            uint32_t* d = reinterpret_cast<uint32_t*>(dst_base + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u);
            for (int x = 0; x < w; ++x) {
                d[x] = s[x] | 0xFF000000u;
            }
        }
    } else if (sd.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
        for (int y = 0; y < h; ++y) {
            const uint8_t* s = src_base + static_cast<size_t>(y) * mapped.RowPitch;
            uint8_t* d = dst_base + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
            for (int x = 0; x < w; ++x) {
                d[x * 4 + 0] = s[x * 4 + 2];
                d[x * 4 + 1] = s[x * 4 + 1];
                d[x * 4 + 2] = s[x * 4 + 0];
                d[x * 4 + 3] = 255;
            }
        }
    } else {
        wgc_->context->Unmap(wgc_->staging_tex.Get(), 0);
        res.error = "Unsupported WGC format";
        return res;
    }

    wgc_->context->Unmap(wgc_->staging_tex.Get(), 0);
    res.ok = true;
    return res;
}

BgraImage FastScreenCapturer::CaptureGdiRegion(HWND target_wnd, const RectI& region) {
    return CaptureRectGdi(target_wnd, 1.0f, 1.0f, &region).image;
}

CaptureFrameResult FastScreenCapturer::CaptureRectGdi(HWND target_wnd, float w_ratio, float h_ratio, const RectI* region) {
    CaptureFrameResult res{};
    res.used_hdr = false;

    HMONITOR mon = (target_wnd && IsWindow(target_wnd))
                       ? MonitorFromWindow(target_wnd, MONITOR_DEFAULTTONEAREST)
                       : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) {
        res.error = "GetMonitorInfoW failed";
        return res;
    }

    const RECT base = ResolveTargetCaptureRect(target_wnd, mi.rcMonitor);

    const int base_w = std::max<int>(1, static_cast<int>(base.right - base.left));
    const int base_h = std::max<int>(1, static_cast<int>(base.bottom - base.top));
    res.full_width = base_w;
    res.full_height = base_h;

    if (region && (!region->Valid() || !region->MatchesResolution(base_w, base_h) ||
                   region->x < 0 || region->y < 0 || region->x > base_w - region->w || region->y > base_h - region->h)) {
        res.error = "Invalid capture region";
        return res;
    }
    const int x = base.left + (region ? region->x : 0);
    const int y = base.top + (region ? region->y : 0);
    const int w = region ? region->w : std::clamp<int>(static_cast<int>(base_w * w_ratio), std::min(64, base_w), base_w);
    const int h = region ? region->h : std::clamp<int>(static_cast<int>(base_h * h_ratio), std::min(64, base_h), base_h);

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) {
        res.error = "GetDC failed";
        return res;
    }
    if (EnsureGdiBuffer(screen_dc, w, h)) {
        if (BitBlt(gdi_mem_dc_, 0, 0, w, h, screen_dc, x, y, SRCCOPY)) {
            res.image.width = w;
            res.image.height = h;
            const size_t px_count = static_cast<size_t>(w) * static_cast<size_t>(h);
            res.image.bgra.resize(px_count * 4u);
            const auto* src32 = static_cast<const uint32_t*>(gdi_bits_);
            auto* dst32 = reinterpret_cast<uint32_t*>(res.image.bgra.data());
            for (size_t i = 0; i < px_count; ++i) {
                dst32[i] = src32[i] | 0xFF000000u;
            }
            res.ok = true;
        } else {
            res.error = "BitBlt failed";
        }
    } else {
        res.error = "CreateDIBSection failed";
    }
    ReleaseDC(nullptr, screen_dc);
    return res;
}

CaptureFrameResult FastScreenCapturer::CaptureRect(HWND target_wnd, float w_ratio, float h_ratio,
                                                    CaptureBackend backend, UINT timeout_ms) {
    const auto start = std::chrono::steady_clock::now();
    auto result = backend == CaptureBackend::GdiSafe
                      ? CaptureRectGdi(target_wnd, w_ratio, h_ratio)
                      : CaptureRectWgc(target_wnd, w_ratio, h_ratio, timeout_ms);
    if (!result.ok && backend != CaptureBackend::GdiSafe) {
        auto fallback = CaptureRectGdi(target_wnd, w_ratio, h_ratio);
        if (fallback.ok) {
            fallback.setup_ms = result.setup_ms;
            result = std::move(fallback);
        }
    }
    result.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return result;
}

CaptureFrameResult FastScreenCapturer::CaptureHudRoi(HWND target_wnd,
                                                     float width_ratio,
                                                     float height_ratio,
                                                     CaptureBackend backend) {
    return CaptureRect(target_wnd, width_ratio, height_ratio, backend, 80);
}

CaptureFrameResult FastScreenCapturer::CaptureFullFrame(HWND target_wnd,
                                                        CaptureBackend backend,
                                                        bool keep_buffer) {
    auto res = CaptureRect(target_wnd, 1.0f, 1.0f, backend, 100);

    if (!keep_buffer) {
        // Memory hygiene: release oversized full-frame DIB / staging texture immediately after a rare full-screen scan
        // so 4+6 Loadout mode never keeps ~33-66 MB allocated indefinitely.
        if (static_cast<int64_t>(gdi_w_) * static_cast<int64_t>(gdi_h_) >= 1280LL * 720LL) {
            ReleaseGdiCache();
        }
        if (wgc_ && static_cast<int64_t>(wgc_->staging_w) * static_cast<int64_t>(wgc_->staging_h) >= 1280LL * 720LL) {
            wgc_->staging_tex.Reset();
            wgc_->staging_w = 0;
            wgc_->staging_h = 0;
            wgc_->staging_fmt = DXGI_FORMAT_UNKNOWN;
        }
    }
    return res;
}

bool FastScreenCapturer::SavePng(const BgraImage& img, const std::filesystem::path& path, std::string& err_out) {
    err_out.clear();
    if (!wic_factory_ || img.Empty()) {
        err_out = "WIC unavailable or empty image";
        return false;
    }
    if (!path.parent_path().empty()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            err_out = "create_directories failed (" + WideToUtf8(path.parent_path().wstring()) +
                      "): code=" + std::to_string(ec.value());
            return false;
        }
    }

    const std::filesystem::path tmp_path(path.wstring() + L".tmp");
    const std::string utf8_path = WideToUtf8(path.wstring());
    const std::string utf8_tmp = WideToUtf8(tmp_path.wstring());

    {
        ComPtr<IWICStream> stream;
        HRESULT hr = wic_factory_->CreateStream(&stream);
        if (FAILED(hr)) {
            err_out = "WIC CreateStream failed: " + HrHex(hr);
            return false;
        }
        hr = stream->InitializeFromFilename(tmp_path.c_str(), GENERIC_WRITE);
        if (FAILED(hr)) {
            err_out = "WIC InitializeFromFilename failed (" + utf8_tmp + "): " + HrHex(hr);
            return false;
        }

        ComPtr<IWICBitmapEncoder> enc;
        hr = wic_factory_->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
        if (FAILED(hr)) {
            stream.Reset();
            DeleteFileW(tmp_path.c_str());
            err_out = "WIC CreateEncoder failed: " + HrHex(hr);
            return false;
        }
        hr = enc->Initialize(stream.Get(), WICBitmapEncoderNoCache);
        if (FAILED(hr)) {
            enc.Reset();
            stream.Reset();
            DeleteFileW(tmp_path.c_str());
            err_out = "WIC Encoder Initialize failed: " + HrHex(hr);
            return false;
        }

        ComPtr<IWICBitmapFrameEncode> frame;
        hr = enc->CreateNewFrame(&frame, nullptr);
        if (FAILED(hr)) {
            enc.Reset();
            stream.Reset();
            DeleteFileW(tmp_path.c_str());
            err_out = "WIC CreateNewFrame failed: " + HrHex(hr);
            return false;
        }
        hr = frame->Initialize(nullptr);
        if (FAILED(hr)) {
            frame.Reset();
            enc.Reset();
            stream.Reset();
            DeleteFileW(tmp_path.c_str());
            err_out = "WIC Frame Initialize failed: " + HrHex(hr);
            return false;
        }
        hr = frame->SetSize(static_cast<UINT>(img.width), static_cast<UINT>(img.height));
        if (FAILED(hr)) {
            frame.Reset();
            enc.Reset();
            stream.Reset();
            DeleteFileW(tmp_path.c_str());
            err_out = "WIC Frame SetSize failed: " + HrHex(hr);
            return false;
        }

        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        hr = frame->SetPixelFormat(&fmt);
        if (FAILED(hr)) {
            frame.Reset();
            enc.Reset();
            stream.Reset();
            DeleteFileW(tmp_path.c_str());
            err_out = "WIC Frame SetPixelFormat failed: " + HrHex(hr);
            return false;
        }
        hr = frame->WritePixels(static_cast<UINT>(img.height), static_cast<UINT>(img.width) * 4u,
                                static_cast<UINT>(img.bgra.size()),
                                const_cast<BYTE*>(img.bgra.data()));
        if (FAILED(hr)) {
            frame.Reset();
            enc.Reset();
            stream.Reset();
            DeleteFileW(tmp_path.c_str());
            err_out = "WIC Frame WritePixels failed: " + HrHex(hr);
            return false;
        }
        hr = frame->Commit();
        if (FAILED(hr)) {
            frame.Reset();
            enc.Reset();
            stream.Reset();
            DeleteFileW(tmp_path.c_str());
            err_out = "WIC Frame Commit failed: " + HrHex(hr);
            return false;
        }
        hr = enc->Commit();
        if (FAILED(hr)) {
            frame.Reset();
            enc.Reset();
            stream.Reset();
            DeleteFileW(tmp_path.c_str());
            err_out = "WIC Encoder Commit failed: " + HrHex(hr);
            return false;
        }
    }

    if (!MoveFileExW(tmp_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD gle = GetLastError();
        DeleteFileW(tmp_path.c_str());
        err_out = "MoveFileExW failed (" + utf8_path + "): win32=" + std::to_string(gle);
        return false;
    }
    return true;
}

bool FastScreenCapturer::LoadPng(const std::filesystem::path& path, BgraImage& out_img, std::string& err_out) {
    err_out.clear();
    if (!wic_factory_) {
        err_out = "WIC unavailable";
        return false;
    }
    const std::string utf8_path = WideToUtf8(path.wstring());

    ComPtr<IWICBitmapDecoder> dec;
    HRESULT hr = wic_factory_->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                         WICDecodeMetadataCacheOnDemand, &dec);
    if (FAILED(hr)) {
        err_out = "Cannot decode PNG (" + utf8_path + "): " + HrHex(hr);
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    hr = dec->GetFrame(0, &frame);
    if (FAILED(hr)) {
        err_out = "WIC GetFrame failed (" + utf8_path + "): " + HrHex(hr);
        return false;
    }
    ComPtr<IWICFormatConverter> conv;
    hr = wic_factory_->CreateFormatConverter(&conv);
    if (FAILED(hr)) {
        err_out = "WIC CreateFormatConverter failed: " + HrHex(hr);
        return false;
    }
    hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                          nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        err_out = "WIC FormatConverter Initialize failed (" + utf8_path + "): " + HrHex(hr);
        return false;
    }
    UINT w = 0, h = 0;
    hr = conv->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0 || w > 8192 || h > 8192) {
        err_out = "Invalid PNG dimensions (" + utf8_path + "): " + std::to_string(w) + "x" + std::to_string(h);
        return false;
    }
    out_img.width = static_cast<int>(w);
    out_img.height = static_cast<int>(h);
    out_img.bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    hr = conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(out_img.bgra.size()), out_img.bgra.data());
    if (FAILED(hr)) {
        out_img = {};
        err_out = "WIC CopyPixels failed (" + utf8_path + "): " + HrHex(hr);
        return false;
    }
    return true;
}

}  // namespace hd2
