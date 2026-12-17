#include "capture.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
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
    current_monitor_device_.clear();
    output_color_space_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    last_sdr_white_query_ms_ = 0;
    dxgi_has_valid_frame_ = false;
}

void FastScreenCapturer::RebuildFp16Lut(float sdr_white_nits) {
    if (fp16_to_srgb_lut_.size() == 65536u && std::fabs(lut_built_for_nits_ - sdr_white_nits) < 1.0f) return;
    fp16_to_srgb_lut_.resize(65536u);
    for (uint32_t i = 0; i < 65536u; ++i) {
        fp16_to_srgb_lut_[i] = ScRgbLinearToSrgb8(HalfToFloat(static_cast<uint16_t>(i)), sdr_white_nits);
    }
    lut_built_for_nits_ = sdr_white_nits;
}

void FastScreenCapturer::RebuildPq10Lut(float sdr_white_nits, bool studio_range) {
    if (pq10_to_linear_lut_.size() == 1024u &&
        linear_to_srgb_lut_.size() == 4096u &&
        pq_lut_studio_range_ == studio_range &&
        std::fabs(pq_lut_built_for_nits_ - sdr_white_nits) < 1.0f) {
        return;
    }

    // SMPTE ST.2084 (PQ EOTF) constants
    constexpr double kM1 = 2610.0 / 16384.0;
    constexpr double kM2 = (2523.0 / 4096.0) * 128.0;
    constexpr double kC1 = 3424.0 / 4096.0;
    constexpr double kC2 = (2413.0 / 4096.0) * 32.0;
    constexpr double kC3 = (2392.0 / 4096.0) * 32.0;
    const double sdr_nits = std::max(80.0, static_cast<double>(sdr_white_nits));

    pq10_to_linear_lut_.resize(1024u);
    for (uint32_t i = 0; i < 1024u; ++i) {
        const double e = studio_range
                             ? std::clamp((static_cast<double>(i) - 64.0) / (940.0 - 64.0), 0.0, 1.0)
                             : (static_cast<double>(i) / 1023.0);
        if (e <= 0.0) {
            pq10_to_linear_lut_[i] = 0.0f;
            continue;
        }
        const double ep = std::pow(e, 1.0 / kM2);
        const double num = std::max(ep - kC1, 0.0);
        const double den = std::max(kC2 - kC3 * ep, 1e-6);
        const double l_norm = std::pow(num / den, 1.0 / kM1);
        const double l_nits = l_norm * 10000.0;
        pq10_to_linear_lut_[i] = static_cast<float>(l_nits / sdr_nits);
    }

    if (linear_to_srgb_lut_.size() != 4096u) {
        linear_to_srgb_lut_.resize(4096u);
        for (uint32_t i = 0; i < 4096u; ++i) {
            const float v = static_cast<float>(i) / 4095.0f;
            const float srgb = (v <= 0.0031308f)
                                   ? (12.92f * v)
                                   : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
            linear_to_srgb_lut_[i] = static_cast<uint8_t>(std::lround(std::clamp(srgb, 0.0f, 1.0f) * 255.0f));
        }
    }

    pq_lut_built_for_nits_ = sdr_white_nits;
    pq_lut_studio_range_ = studio_range;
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
    HMONITOR mon = (target_wnd && IsWindow(target_wnd))
                       ? MonitorFromWindow(target_wnd, MONITOR_DEFAULTTONEAREST)
                       : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!mon) {
        err_out = "MonitorFromWindow failed";
        return false;
    }
    if (duplication_ && current_monitor_ == mon) {
        const uint64_t now_ms = GetTickCount64();
        if (!current_monitor_device_.empty() &&
            (now_ms < last_sdr_white_query_ms_ || (now_ms - last_sdr_white_query_ms_) >= 10000ULL)) {
            sdr_white_nits_ = QuerySdrWhiteLevelNits(current_monitor_device_);
            last_sdr_white_query_ms_ = now_ms;
        }
        return true;
    }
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
    current_monitor_device_ = mi.szDevice;
    sdr_white_nits_ = QuerySdrWhiteLevelNits(current_monitor_device_);
    last_sdr_white_query_ms_ = GetTickCount64();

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

    output_color_space_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    ComPtr<IDXGIOutput6> output6;
    if (SUCCEEDED(matched_output.As(&output6))) {
        DXGI_OUTPUT_DESC1 desc1{};
        if (SUCCEEDED(output6->GetDesc1(&desc1))) {
            output_color_space_ = desc1.ColorSpace;
        }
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
    HRESULT hr = E_FAIL;
    constexpr int kMaxBlankRetries = 3;
    for (int attempt = 0; attempt <= kMaxBlankRetries; ++attempt) {
        const UINT wait_ms = (attempt == 0) ? timeout_ms : std::min<UINT>(timeout_ms, 25u);
        fi = {};
        desktop_res.Reset();
        hr = duplication_->AcquireNextFrame(wait_ms, &fi, &desktop_res);
        if (attempt == 0 &&
            (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_REMOVED)) {
            ReleaseDuplication();
            if (!EnsureInitForWindow(target_wnd, err)) {
                res.error = "DXGI reinit failed: " + err;
                return res;
            }
            hr = duplication_->AcquireNextFrame(wait_ms, &fi, &desktop_res);
        }
        if (FAILED(hr)) {
            if (hr != DXGI_ERROR_WAIT_TIMEOUT) {
                ReleaseDuplication();
            }
            res.error = "AcquireNextFrame failed: " + HrHex(hr);
            return res;
        }
        if (fi.LastPresentTime.QuadPart != 0) {
            dxgi_has_valid_frame_ = true;
            break;
        }
        // Blank / cursor-only frame (LastPresentTime == 0): retry up to 3 times before accepting or falling back to GDI.
        if (attempt < kMaxBlankRetries) {
            desktop_res.Reset();
            duplication_->ReleaseFrame();
        } else if (!dxgi_has_valid_frame_) {
            desktop_res.Reset();
            duplication_->ReleaseFrame();
            res.error = "AcquireNextFrame returned blank frame after init (LastPresentTime=0)";
            return res;
        }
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
        res.error = "As ID3D11Texture2D failed: " + HrHex(hr);
        return res;
    }

    D3D11_TEXTURE2D_DESC sd{};
    desktop_tex->GetDesc(&sd);

    const RECT base = ResolveTargetCaptureRect(target_wnd, monitor_rect_);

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
        for (int y = 0; y < h; ++y) {
            const uint32_t* s = reinterpret_cast<const uint32_t*>(src_base + static_cast<size_t>(y) * mapped.RowPitch);
            uint32_t* d = reinterpret_cast<uint32_t*>(dst_base + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u);
            for (int x = 0; x < w; ++x) {
                d[x] = s[x] | 0xFF000000u;
            }
        }
    } else if (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        // Lazy 64KB lookup table: computed only when an FP16 HDR surface is actually captured.
        RebuildFp16Lut(sdr_white_nits_);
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
        const bool is_pq_full = (output_color_space_ == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
        const bool is_pq_studio = (output_color_space_ == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020);
        if (is_pq_full || is_pq_studio) {
            RebuildPq10Lut(sdr_white_nits_, is_pq_studio);
            const float* pq_lin = pq10_to_linear_lut_.data();
            const uint8_t* lin_srgb = linear_to_srgb_lut_.data();
            auto tonemap_srgb8 = [lin_srgb](float v) -> uint8_t {
                if (v <= 0.0f) return 0;
                if (v > 0.85f) {
                    const float excess = v - 0.85f;
                    v = 0.85f + (0.15f * excess) / (0.15f + excess);
                }
                const int idx = std::clamp(static_cast<int>(v * 4095.0f + 0.5f), 0, 4095);
                return lin_srgb[static_cast<size_t>(idx)];
            };
            for (int y = 0; y < h; ++y) {
                const uint32_t* s = reinterpret_cast<const uint32_t*>(src_base + static_cast<size_t>(y) * mapped.RowPitch);
                uint8_t* d = dst_base + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
                for (int x = 0; x < w; ++x) {
                    const uint32_t p = s[x];
                    const float r2020 = pq_lin[p & 0x3FFu];
                    const float g2020 = pq_lin[(p >> 10) & 0x3FFu];
                    const float b2020 = pq_lin[(p >> 20) & 0x3FFu];
                    // ITU-R BT.2020 linear -> BT.709/sRGB linear matrix
                    const float r709 = 1.6604910f * r2020 - 0.5876411f * g2020 - 0.0728499f * b2020;
                    const float g709 = -0.1245505f * r2020 + 1.1328999f * g2020 - 0.0083494f * b2020;
                    const float b709 = -0.0181508f * r2020 - 0.1005789f * g2020 + 1.1187297f * b2020;
                    d[x * 4 + 0] = tonemap_srgb8(b709);
                    d[x * 4 + 1] = tonemap_srgb8(g709);
                    d[x * 4 + 2] = tonemap_srgb8(r709);
                    d[x * 4 + 3] = 255;
                }
            }
        } else {
            for (int y = 0; y < h; ++y) {
                const uint32_t* s = reinterpret_cast<const uint32_t*>(src_base + static_cast<size_t>(y) * mapped.RowPitch);
                uint8_t* d = dst_base + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u;
                for (int x = 0; x < w; ++x) {
                    const uint32_t p = s[x];
                    const uint32_t r10 = p & 0x3FFu;
                    const uint32_t g10 = (p >> 10) & 0x3FFu;
                    const uint32_t b10 = (p >> 20) & 0x3FFu;
                    d[x * 4 + 0] = static_cast<uint8_t>((b10 * 255u + 511u) / 1023u);
                    d[x * 4 + 1] = static_cast<uint8_t>((g10 * 255u + 511u) / 1023u);
                    d[x * 4 + 2] = static_cast<uint8_t>((r10 * 255u + 511u) / 1023u);
                    d[x * 4 + 3] = 255;
                }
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

CaptureFrameResult FastScreenCapturer::CaptureFullFrame(HWND target_wnd,
                                                        CaptureBackend backend,
                                                        bool keep_buffer) {
    CaptureFrameResult res{};
    if (backend == CaptureBackend::GdiSafe) {
        res = CaptureRectGdi(target_wnd, 1.0f, 1.0f);
    } else {
        auto r = CaptureRectDxgi(target_wnd, 1.0f, 1.0f, 80);
        res = r.ok ? std::move(r) : CaptureRectGdi(target_wnd, 1.0f, 1.0f);
    }

    if (!keep_buffer) {
        // Memory hygiene: release oversized full-frame DIB / staging texture immediately after a rare full-screen scan
        // so 4+6 Loadout mode never keeps ~33-66 MB allocated indefinitely.
        if (static_cast<int64_t>(gdi_w_) * static_cast<int64_t>(gdi_h_) >= 1280LL * 720LL) {
            ReleaseGdiCache();
        }
        if (static_cast<int64_t>(staging_w_) * static_cast<int64_t>(staging_h_) >= 1280LL * 720LL) {
            staging_tex_.Reset();
            staging_w_ = 0;
            staging_h_ = 0;
            staging_fmt_ = DXGI_FORMAT_UNKNOWN;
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
