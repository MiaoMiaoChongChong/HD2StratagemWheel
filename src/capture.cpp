#include "capture.hpp"

#include "debug_log.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace hd2 {

using Microsoft::WRL::ComPtr;

namespace {

std::string HrHex(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(hr));
    return std::string(buf);
}

}  // namespace

FastScreenCapturer::FastScreenCapturer() {
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_PPV_ARGS(&wic_factory_));
    RebuildFp16Lut(240.0f);
}

FastScreenCapturer::~FastScreenCapturer() {
    ReleaseDuplication();
}

void FastScreenCapturer::ReleaseDuplication() {
    staging_tex_.Reset();
    staging_w_ = 0;
    staging_h_ = 0;
    staging_fmt_ = DXGI_FORMAT_UNKNOWN;
    duplication_.Reset();
    context_.Reset();
    device_.Reset();
    current_monitor_ = nullptr;
    has_valid_frame_ = false;
}

void FastScreenCapturer::RebuildFp16Lut(float sdr_white_nits) {
    if (std::fabs(lut_built_for_nits_ - sdr_white_nits) < 1.0f) return;
    for (uint32_t i = 0; i < 65536u; ++i) {
        fp16_to_srgb_lut_[i] = ScRgbLinearToSrgb8(HalfToFloat(static_cast<uint16_t>(i)), sdr_white_nits);
    }
    lut_built_for_nits_ = sdr_white_nits;
}

float FastScreenCapturer::QuerySdrWhiteLevelNits(const std::wstring& gdi_device_name) const {
    UINT32 num_paths = 0, num_modes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &num_paths, &num_modes) != ERROR_SUCCESS) {
        return 240.0f;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(num_paths);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(num_modes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &num_paths, paths.data(), &num_modes,
                           modes.data(), nullptr) != ERROR_SUCCESS) {
        return 240.0f;
    }
    for (UINT32 i = 0; i < num_paths; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
        src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src_name.header.size = sizeof(src_name);
        src_name.header.adapterId = paths[i].sourceInfo.adapterId;
        src_name.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) continue;
        if (gdi_device_name == src_name.viewGdiDeviceName) {
            DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
            white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            white.header.size = sizeof(white);
            white.header.adapterId = paths[i].targetInfo.adapterId;
            white.header.id = paths[i].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel > 0) {
                return static_cast<float>(white.SDRWhiteLevel) * 80.0f / 1000.0f;
            }
        }
    }
    return 240.0f;
}

bool FastScreenCapturer::EnsureInitForWindow(HWND target_wnd, std::string& err_out) {
    HMONITOR mon = target_wnd
                       ? MonitorFromWindow(target_wnd, MONITOR_DEFAULTTONEAREST)
                       : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!mon) {
        err_out = "MonitorFromWindow failed";
        return false;
    }
    if (duplication_ && current_monitor_ == mon) return true;
    return InitForMonitor(mon, err_out);
}

bool FastScreenCapturer::InitForMonitor(HMONITOR monitor, std::string& err_out) {
    ReleaseDuplication();

    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(monitor, &mi)) {
        err_out = "GetMonitorInfoW failed";
        return false;
    }
    monitor_rect_ = mi.rcMonitor;
    sdr_white_nits_ = QuerySdrWhiteLevelNits(mi.szDevice);
    RebuildFp16Lut(sdr_white_nits_);

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        err_out = "CreateDXGIFactory1 failed: " + HrHex(hr);
        return false;
    }

    ComPtr<IDXGIAdapter1> matched_adapter;
    ComPtr<IDXGIOutput> matched_output;
    for (UINT a = 0; ; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT o = 0; ; ++o) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
                matched_adapter = adapter;
                matched_output = output;
                break;
            }
        }
        if (matched_output) break;
    }
    if (!matched_adapter || !matched_output) {
        err_out = "Failed to match HMONITOR to DXGI output";
        return false;
    }

    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL actual{};
    hr = D3D11CreateDevice(matched_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, _countof(levels),
                           D3D11_SDK_VERSION, &device_, &actual, &context_);
    if (FAILED(hr)) {
        err_out = "D3D11CreateDevice failed: " + HrHex(hr);
        return false;
    }

    ComPtr<IDXGIOutput5> output5;
    if (SUCCEEDED(matched_output.As(&output5))) {
        const DXGI_FORMAT supported[] = {
            DXGI_FORMAT_R16G16B16A16_FLOAT,
            DXGI_FORMAT_B8G8R8A8_UNORM,
            DXGI_FORMAT_R10G10B10A2_UNORM,
        };
        hr = output5->DuplicateOutput1(device_.Get(), 0, _countof(supported), supported, &duplication_);
    } else {
        hr = E_NOINTERFACE;
    }

    if (FAILED(hr)) {
        ComPtr<IDXGIOutput1> output1;
        if (FAILED(matched_output.As(&output1))) {
            err_out = "IDXGIOutput1 unavailable";
            ReleaseDuplication();
            return false;
        }
        hr = output1->DuplicateOutput(device_.Get(), &duplication_);
        if (FAILED(hr)) {
            err_out = "DuplicateOutput failed: " + HrHex(hr);
            ReleaseDuplication();
            return false;
        }
    }

    current_monitor_ = monitor;
    has_valid_frame_ = false;
    HD2_DLOG("CAP", "DXGI duplication initialized, monitor=" +
                        std::to_string(monitor_rect_.right - monitor_rect_.left) + "x" +
                        std::to_string(monitor_rect_.bottom - monitor_rect_.top) +
                        " sdr_nits=" + std::to_string(static_cast<int>(sdr_white_nits_)));
    return true;
}

bool FastScreenCapturer::EnsureStaging(int w, int h, DXGI_FORMAT fmt, std::string& err_out) {
    if (staging_tex_ && staging_w_ == w && staging_h_ == h && staging_fmt_ == fmt) return true;
    staging_tex_.Reset();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    HRESULT hr = device_->CreateTexture2D(&td, nullptr, &staging_tex_);
    if (FAILED(hr)) {
        err_out = "CreateTexture2D staging failed: " + HrHex(hr);
        return false;
    }
    staging_w_ = w;
    staging_h_ = h;
    staging_fmt_ = fmt;
    return true;
}

CaptureFrameResult FastScreenCapturer::CaptureRectDxgi(HWND target_wnd, float w_ratio, float h_ratio, UINT timeout_ms) {
    CaptureFrameResult res{};
    res.used_dxgi = true;

    std::string err;
    if (!EnsureInitForWindow(target_wnd, err)) {
        res.error = err;
        return res;
    }

    const auto t0 = std::chrono::steady_clock::now();

    DXGI_OUTDUPL_FRAME_INFO fi{};
    ComPtr<IDXGIResource> desktop_res;
    ComPtr<ID3D11Texture2D> desktop_tex;

    // Ensures all frame COM interfaces are released strictly BEFORE ReleaseFrame().
    struct FrameGuard {
        IDXGIOutputDuplication* dup = nullptr;
        ComPtr<IDXGIResource>* res = nullptr;
        ComPtr<ID3D11Texture2D>* tex = nullptr;
        bool active = false;
        void ReleaseNow() {
            if (tex) tex->Reset();
            if (res) res->Reset();
            if (active && dup) {
                dup->ReleaseFrame();
                active = false;
            }
        }
        ~FrameGuard() { ReleaseNow(); }
    } frame_guard{duplication_.Get(), &desktop_res, &desktop_tex, false};

    auto acquire_once = [&](UINT wait_ms) -> HRESULT {
        frame_guard.ReleaseNow();
        fi = {};
        HRESULT ahr = duplication_->AcquireNextFrame(wait_ms, &fi, &desktop_res);
        if (SUCCEEDED(ahr)) {
            frame_guard.dup = duplication_.Get();
            frame_guard.active = true;
        }
        return ahr;
    };

    HRESULT hr = acquire_once(timeout_ms);
    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_REMOVED) {
        HD2_DLOG("CAP", "DXGI AcquireNextFrame transient/device error " + HrHex(hr) + ", reinitializing");
        frame_guard.ReleaseNow();
        ReleaseDuplication();
        if (!EnsureInitForWindow(target_wnd, err)) {
            res.error = "DXGI reinit failed: " + err;
            return res;
        }
        hr = acquire_once(timeout_ms);
    }
    if (FAILED(hr)) {
        // Release broken duplication on any non-timeout fatal error (e.g., E_ACCESSDENIED / INVALID_CALL / SESSION_DISCONNECTED)
        // so subsequent captures can cleanly reinitialize instead of staying permanently stuck on GDI.
        if (hr != DXGI_ERROR_WAIT_TIMEOUT) {
            HD2_DLOG("CAP", "DXGI AcquireNextFrame failed " + HrHex(hr) + ", releasing duplication");
            frame_guard.ReleaseNow();
            ReleaseDuplication();
        }
        res.error = "AcquireNextFrame failed: " + HrHex(hr);
        return res;
    }

    // Immediately after DuplicateOutput init, a cursor-only update can return LastPresentTime==0 with an uninitialized black surface.
    if (!has_valid_frame_ && fi.LastPresentTime.QuadPart == 0) {
        hr = acquire_once(timeout_ms);
        if (FAILED(hr) || fi.LastPresentTime.QuadPart == 0) {
            if (FAILED(hr) && hr != DXGI_ERROR_WAIT_TIMEOUT) {
                frame_guard.ReleaseNow();
                ReleaseDuplication();
            }
            res.error = "DXGI initial frame had no desktop present yet";
            return res;
        }
    }
    if (fi.LastPresentTime.QuadPart != 0) {
        has_valid_frame_ = true;
    }

    hr = desktop_res.As(&desktop_tex);
    if (FAILED(hr) || !desktop_tex) {
        res.error = "As ID3D11Texture2D failed";
        return res;
    }

    D3D11_TEXTURE2D_DESC sd{};
    desktop_tex->GetDesc(&sd);
    if (sd.Width == 0 || sd.Height == 0) {
        res.error = "DXGI texture has zero dimensions";
        return res;
    }

    RECT base = monitor_rect_;
    RECT wnd_rect{};
    if (target_wnd && IsWindow(target_wnd) && GetWindowRect(target_wnd, &wnd_rect)) {
        RECT inter{};
        if (IntersectRect(&inter, &wnd_rect, &monitor_rect_)) base = inter;
    }

    const int base_w = std::max<int>(1, static_cast<int>(base.right - base.left));
    const int base_h = std::max<int>(1, static_cast<int>(base.bottom - base.top));
    res.full_width = base_w;
    res.full_height = base_h;

    const int tex_w = static_cast<int>(sd.Width);
    const int tex_h = static_cast<int>(sd.Height);
    const int rel_x = std::clamp<int>(static_cast<int>(base.left - monitor_rect_.left), 0, tex_w - 1);
    const int rel_y = std::clamp<int>(static_cast<int>(base.top - monitor_rect_.top), 0, tex_h - 1);
    const int max_w = tex_w - rel_x;
    const int max_h = tex_h - rel_y;
    if (max_w <= 0 || max_h <= 0) {
        res.error = "DXGI capture ROI out of bounds";
        return res;
    }
    const int w = std::clamp<int>(static_cast<int>(base_w * w_ratio), std::min(64, max_w), max_w);
    const int h = std::clamp<int>(static_cast<int>(base_h * h_ratio), std::min(64, max_h), max_h);

    if (!EnsureStaging(w, h, sd.Format, err)) {
        res.error = err;
        return res;
    }

    D3D11_BOX box{
        static_cast<UINT>(rel_x), static_cast<UINT>(rel_y), 0u,
        static_cast<UINT>(rel_x + w), static_cast<UINT>(rel_y + h), 1u,
    };
    context_->CopySubresourceRegion(staging_tex_.Get(), 0, 0, 0, 0, desktop_tex.Get(), 0, &box);

    // Release DXGI frame immediately after GPU copy, before CPU readback.
    frame_guard.ReleaseNow();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context_->Map(staging_tex_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        res.error = "Map staging failed: " + HrHex(hr);
        return res;
    }

    struct MapGuard {
        ID3D11DeviceContext* ctx = nullptr;
        ID3D11Resource* res = nullptr;
        ~MapGuard() {
            if (ctx && res) ctx->Unmap(res, 0);
        }
    } map_guard{context_.Get(), staging_tex_.Get()};

    res.image.width = w;
    res.image.height = h;
    res.image.bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);

    const uint8_t* src_base = static_cast<const uint8_t*>(mapped.pData);
    uint8_t* dst_base = res.image.bgra.data();

    if (sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        const size_t row_bytes = static_cast<size_t>(w) * 4u;
        for (int y = 0; y < h; ++y) {
            std::memcpy(dst_base + static_cast<size_t>(y) * row_bytes,
                        src_base + static_cast<size_t>(y) * mapped.RowPitch,
                        row_bytes);
        }
    } else if (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        // Ultra-fast 64KB lookup table: zero floating-point math / zero std::pow per pixel!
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
    } else if (sd.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
        for (int y = 0; y < h; ++y) {
            const uint32_t* s = reinterpret_cast<const uint32_t*>(src_base + static_cast<size_t>(y) * mapped.RowPitch);
            uint8_t* d = dst_base + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
            for (int x = 0; x < w; ++x) {
                const uint32_t p = s[x];
                d[x * 4 + 0] = static_cast<uint8_t>(((p >> 20) & 0x3FFu) >> 2);
                d[x * 4 + 1] = static_cast<uint8_t>(((p >> 10) & 0x3FFu) >> 2);
                d[x * 4 + 2] = static_cast<uint8_t>((p & 0x3FFu) >> 2);
                d[x * 4 + 3] = 255;
            }
        }
    } else {
        res.error = "Unsupported DXGI format";
        return res;
    }

    res.elapsed_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t0).count();
    res.ok = true;
    return res;
}

CaptureFrameResult FastScreenCapturer::CaptureRectGdi(HWND target_wnd, float w_ratio, float h_ratio) {
    CaptureFrameResult res{};
    res.used_dxgi = false;

    HMONITOR mon = target_wnd
                       ? MonitorFromWindow(target_wnd, MONITOR_DEFAULTTONEAREST)
                       : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) {
        res.error = "GetMonitorInfoW failed";
        return res;
    }

    RECT base = mi.rcMonitor;
    RECT wnd_rect{};
    if (target_wnd && IsWindow(target_wnd) && GetWindowRect(target_wnd, &wnd_rect)) {
        RECT inter{};
        if (IntersectRect(&inter, &wnd_rect, &mi.rcMonitor)) base = inter;
    }

    const int base_w = std::max<int>(1, static_cast<int>(base.right - base.left));
    const int base_h = std::max<int>(1, static_cast<int>(base.bottom - base.top));
    res.full_width = base_w;
    res.full_height = base_h;

    const int w = std::clamp<int>(static_cast<int>(base_w * w_ratio), std::min(64, base_w), base_w);
    const int h = std::clamp<int>(static_cast<int>(base_h * h_ratio), std::min(64, base_h), base_h);

    const auto t0 = std::chrono::steady_clock::now();
    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) {
        res.error = "GetDC failed";
        return res;
    }
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    if (!mem_dc) {
        ReleaseDC(nullptr, screen_dc);
        res.error = "CreateCompatibleDC failed";
        return res;
    }
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib && bits) {
        HGDIOBJ old = SelectObject(mem_dc, dib);
        if (BitBlt(mem_dc, 0, 0, w, h, screen_dc, base.left, base.top, SRCCOPY)) {
            res.image.width = w;
            res.image.height = h;
            res.image.bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
            std::memcpy(res.image.bgra.data(), bits, res.image.bgra.size());
            for (size_t i = 3; i < res.image.bgra.size(); i += 4) res.image.bgra[i] = 255;
            res.ok = true;
        } else {
            res.error = "BitBlt failed";
        }
        SelectObject(mem_dc, old);
    } else {
        res.error = "CreateDIBSection failed";
    }
    if (dib) DeleteObject(dib);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);

    res.elapsed_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t0).count();
    return res;
}

CaptureFrameResult FastScreenCapturer::CaptureHudRoi(HWND target_wnd, float width_ratio, float height_ratio) {
    // Try fast DXGI first (25ms wait for live 60-144Hz game frame); fallback to GDI if desktop is static.
    auto r = CaptureRectDxgi(target_wnd, width_ratio, height_ratio, 35);
    if (r.ok) return r;
    HD2_DLOG("CAP", "CaptureHudRoi DXGI fallback -> GDI: " + r.error);
    auto g = CaptureRectGdi(target_wnd, width_ratio, height_ratio);
    if (g.ok) return g;
    return r;
}

CaptureFrameResult FastScreenCapturer::CaptureFullFrame(HWND target_wnd) {
    auto r = CaptureRectDxgi(target_wnd, 1.0f, 1.0f, 80);
    if (r.ok) return r;
    return CaptureRectGdi(target_wnd, 1.0f, 1.0f);
}

bool FastScreenCapturer::SavePng(const BgraImage& img, const std::filesystem::path& path, std::string& err_out) {
    if (!wic_factory_ || img.Empty()) {
        err_out = "WIC unavailable or empty image";
        return false;
    }
    if (path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    ComPtr<IWICStream> stream;
    if (FAILED(wic_factory_->CreateStream(&stream))) { err_out = "WIC CreateStream failed"; return false; }
    if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) { err_out = "WIC InitializeFromFilename failed"; return false; }

    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(wic_factory_->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) { err_out = "WIC CreateEncoder failed"; return false; }
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) { err_out = "WIC Encoder Initialize failed"; return false; }

    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(enc->CreateNewFrame(&frame, nullptr))) { err_out = "WIC CreateNewFrame failed"; return false; }
    if (FAILED(frame->Initialize(nullptr))) { err_out = "WIC Frame Initialize failed"; return false; }
    if (FAILED(frame->SetSize(static_cast<UINT>(img.width), static_cast<UINT>(img.height)))) { err_out = "WIC SetSize failed"; return false; }

    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt)) || fmt != GUID_WICPixelFormat32bppBGRA) {
        err_out = "WIC SetPixelFormat 32bppBGRA unsupported";
        return false;
    }
    if (FAILED(frame->WritePixels(static_cast<UINT>(img.height), static_cast<UINT>(img.width) * 4u,
                                  static_cast<UINT>(img.bgra.size()),
                                  const_cast<BYTE*>(img.bgra.data())))) {
        err_out = "WIC WritePixels failed";
        return false;
    }
    if (FAILED(frame->Commit()) || FAILED(enc->Commit())) {
        err_out = "WIC Commit failed";
        return false;
    }
    return true;
}

bool FastScreenCapturer::LoadPng(const std::filesystem::path& path, BgraImage& out_img, std::string& err_out) {
    if (!wic_factory_) {
        err_out = "WIC unavailable";
        return false;
    }
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic_factory_->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                       WICDecodeMetadataCacheOnDemand, &dec))) {
        err_out = "Cannot decode PNG";
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) { err_out = "WIC GetFrame failed"; return false; }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic_factory_->CreateFormatConverter(&conv))) { err_out = "WIC CreateFormatConverter failed"; return false; }
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        err_out = "WIC FormatConverter Initialize failed";
        return false;
    }
    UINT w = 0, h = 0;
    conv->GetSize(&w, &h);
    if (w == 0 || h == 0 || w > 8192 || h > 8192) {
        err_out = "Invalid PNG dimensions";
        return false;
    }
    out_img.width = static_cast<int>(w);
    out_img.height = static_cast<int>(h);
    out_img.bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    if (FAILED(conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(out_img.bgra.size()),
                                out_img.bgra.data()))) {
        err_out = "WIC CopyPixels failed";
        return false;
    }
    return true;
}

}  // namespace hd2
