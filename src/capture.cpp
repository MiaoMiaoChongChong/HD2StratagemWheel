#include "capture.hpp"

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

void FastScreenCapturer::ReleaseDuplication() {
    staging_tex_.Reset();
    staging_w_ = 0;
    staging_h_ = 0;
    staging_fmt_ = DXGI_FORMAT_UNKNOWN;
    duplication_.Reset();
    context_.Reset();
    device_.Reset();
    current_monitor_ = nullptr;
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
    HRESULT hr = duplication_->AcquireNextFrame(timeout_ms, &fi, &desktop_res);
    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_REMOVED) {
        ReleaseDuplication();
        if (!EnsureInitForWindow(target_wnd, err)) {
            res.error = "DXGI reinit failed: " + err;
            return res;
        }
        hr = duplication_->AcquireNextFrame(timeout_ms, &fi, &desktop_res);
    }
    if (FAILED(hr)) {
        if (hr != DXGI_ERROR_WAIT_TIMEOUT) {
            ReleaseDuplication();
        }
        res.error = "AcquireNextFrame failed: " + HrHex(hr);
        return res;
    }

    // Use a reference (never `&desktop_res`, because WRL ComPtr::operator& calls ReleaseAndGetAddressOf!).
    struct Releaser {
        IDXGIOutputDuplication* dup;
        ComPtr<IDXGIResource>& res;
        ~Releaser() {
            res.Reset();
            if (dup) dup->ReleaseFrame();
        }
    } releaser{duplication_.Get(), desktop_res};

    ComPtr<ID3D11Texture2D> desktop_tex;
    hr = desktop_res.As(&desktop_tex);
    if (FAILED(hr)) {
        res.error = "As ID3D11Texture2D failed";
        return res;
    }

    D3D11_TEXTURE2D_DESC sd{};
    desktop_tex->GetDesc(&sd);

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

    if (sd.Width == 0 || sd.Height == 0) {
        res.error = "Zero DXGI texture dimensions";
        return res;
    }
    const int rel_x = std::clamp<int>(static_cast<int>(base.left - monitor_rect_.left), 0, static_cast<int>(sd.Width) - 1);
    const int rel_y = std::clamp<int>(static_cast<int>(base.top - monitor_rect_.top), 0, static_cast<int>(sd.Height) - 1);
    const int max_w = static_cast<int>(sd.Width) - rel_x;
    const int max_h = static_cast<int>(sd.Height) - rel_y;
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

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context_->Map(staging_tex_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            releaser.res.Reset();
            releaser.dup = nullptr;
            ReleaseDuplication();
        }
        res.error = "Map staging failed: " + HrHex(hr);
        return res;
    }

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
        context_->Unmap(staging_tex_.Get(), 0);
        res.error = "Unsupported DXGI format";
        return res;
    }

    context_->Unmap(staging_tex_.Get(), 0);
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
    if (EnsureGdiBuffer(screen_dc, w, h)) {
        if (BitBlt(gdi_mem_dc_, 0, 0, w, h, screen_dc, base.left, base.top, SRCCOPY)) {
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

    res.elapsed_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t0).count();
    return res;
}

CaptureFrameResult FastScreenCapturer::CaptureHudRoi(HWND target_wnd,
                                                     float width_ratio,
                                                     float height_ratio,
                                                     CaptureBackend backend) {
    if (backend == CaptureBackend::GdiSafe) {
        return CaptureRectGdi(target_wnd, width_ratio, height_ratio);
    }
    // Optional DXGI mode: try DXGI first, fallback to GDI if static timeout/error.
    auto r = CaptureRectDxgi(target_wnd, width_ratio, height_ratio, 35);
    if (r.ok) return r;
    auto g = CaptureRectGdi(target_wnd, width_ratio, height_ratio);
    if (g.ok) return g;
    return r;
}

CaptureFrameResult FastScreenCapturer::CaptureFullFrame(HWND target_wnd, CaptureBackend backend) {
    if (backend == CaptureBackend::GdiSafe) {
        return CaptureRectGdi(target_wnd, 1.0f, 1.0f);
    }
    auto r = CaptureRectDxgi(target_wnd, 1.0f, 1.0f, 80);
    if (r.ok) return r;
    return CaptureRectGdi(target_wnd, 1.0f, 1.0f);
}

bool FastScreenCapturer::SavePng(const BgraImage& img, const std::filesystem::path& path, std::string& err_out) {
    if (!wic_factory_ || img.Empty()) {
        err_out = "WIC unavailable or empty image";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    ComPtr<IWICStream> stream;
    if (FAILED(wic_factory_->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;

    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(wic_factory_->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(enc->CreateNewFrame(&frame, nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;
    if (FAILED(frame->SetSize(static_cast<UINT>(img.width), static_cast<UINT>(img.height)))) return false;

    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt))) return false;
    if (FAILED(frame->WritePixels(static_cast<UINT>(img.height), static_cast<UINT>(img.width) * 4u,
                                  static_cast<UINT>(img.bgra.size()),
                                  const_cast<BYTE*>(img.bgra.data())))) return false;
    if (FAILED(frame->Commit()) || FAILED(enc->Commit())) return false;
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
    if (FAILED(dec->GetFrame(0, &frame))) return false;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic_factory_->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
    UINT w = 0, h = 0;
    conv->GetSize(&w, &h);
    if (w == 0 || h == 0 || w > 8192 || h > 8192) return false;
    out_img.width = static_cast<int>(w);
    out_img.height = static_cast<int>(h);
    out_img.bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    return SUCCEEDED(conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(out_img.bgra.size()),
                                      out_img.bgra.data()));
}

}  // namespace hd2
