#include "wheel_overlay.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace hd2 {

namespace {

constexpr wchar_t kWheelClassName[] = L"HD2StratagemWheelOverlayWnd";

std::wstring TruncateWide(const std::wstring& s, size_t max_chars) {
    if (s.size() <= max_chars) return s;
    return s.substr(0, max_chars - 1) + L"…";
}

}  // namespace

WheelOverlay::~WheelOverlay() {
    Shutdown();
}

LRESULT CALLBACK WheelOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool WheelOverlay::Initialize(HINSTANCE hinst, std::string& err_out) {
    hinst_ = hinst;

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_factory_.GetAddressOf()))) {
        err_out = "D2D1CreateFactory failed";
        return false;
    }
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dwrite_factory_.GetAddressOf())))) {
        err_out = "DWriteCreateFactory failed";
        return false;
    }

    auto make_fmt = [&](const wchar_t* family, const wchar_t* locale, float size,
                        DWRITE_FONT_WEIGHT weight, bool with_ellipsis, float line_spacing,
                        Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dwrite_factory_->CreateTextFormat(
                family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, size, locale, &out))) {
            return false;
        }
        out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (line_spacing > 0.0f) {
            out->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, line_spacing, line_spacing * 0.8f);
        }
        if (with_ellipsis) {
            DWRITE_TRIMMING trimming{};
            trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(dwrite_factory_->CreateEllipsisTrimmingSign(out.Get(), &ellipsis))) {
                out->SetTrimming(&trimming, ellipsis.Get());
            }
        }
        return true;
    };

    if (!make_fmt(L"Microsoft YaHei UI", L"zh-CN", 15.5f, DWRITE_FONT_WEIGHT_BOLD, true, 0.0f, font_center_title_) ||
        !make_fmt(L"Segoe UI", L"en-US", 13.0f, DWRITE_FONT_WEIGHT_BOLD, true, 14.5f, font_center_title_en_) ||
        !make_fmt(L"Microsoft YaHei UI", L"zh-CN", 16.0f, DWRITE_FONT_WEIGHT_BOLD, false, 0.0f, font_center_code_) ||
        !make_fmt(L"Microsoft YaHei UI", L"zh-CN", 12.8f, DWRITE_FONT_WEIGHT_BOLD, false, 0.0f, font_center_code_compact_) ||
        !make_fmt(L"Microsoft YaHei UI", L"zh-CN", 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, true, 0.0f, font_sector_) ||
        !make_fmt(L"Microsoft YaHei UI", L"zh-CN", 10.8f, DWRITE_FONT_WEIGHT_SEMI_BOLD, true, 0.0f, font_sector_compact_) ||
        !make_fmt(L"Segoe UI", L"en-US", 10.2f, DWRITE_FONT_WEIGHT_SEMI_BOLD, true, 11.4f, font_sector_en_) ||
        !make_fmt(L"Segoe UI", L"en-US", 9.2f, DWRITE_FONT_WEIGHT_SEMI_BOLD, true, 10.2f, font_sector_en_compact_) ||
        !make_fmt(L"Microsoft YaHei UI", L"zh-CN", 12.0f, DWRITE_FONT_WEIGHT_NORMAL, false, 0.0f, font_badge_) ||
        !make_fmt(L"Segoe UI", L"en-US", 11.8f, DWRITE_FONT_WEIGHT_NORMAL, false, 0.0f, font_badge_en_)) {
        err_out = "CreateTextFormat failed";
        return false;
    }
    font_center_code_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    font_center_code_compact_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &WheelOverlay::WndProc;
    wc.hInstance = hinst_;
    wc.lpszClassName = kWheelClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        err_out = "RegisterClassExW failed";
        return false;
    }
    class_registered_ = true;

    const DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
                     WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    hwnd_ = CreateWindowExW(ex, kWheelClassName, L"HD2 Stratagem Wheel", WS_POPUP,
                            0, 0, win_w_, win_h_, nullptr, nullptr, hinst_, nullptr);
    if (!hwnd_) {
        err_out = "CreateWindowExW failed";
        return false;
    }

    // Keep overlay purely software-rendered (zero GPU/D3D11 driver contact) and avoid
    // WDA_EXCLUDEFROMCAPTURE so DWM stays on normal composition paths.
    if (!CreateRenderTargetAndBrushes()) {
        err_out = "CreateDCRenderTarget / CreateSolidColorBrush failed";
        Shutdown();
        return false;
    }

    CenterOnMonitorOf(nullptr, 1.0f);
    return EnsureBackbuffer(win_w_, win_h_);
}

bool WheelOverlay::CreateRenderTargetAndBrushes() {
    if (!d2d_factory_) return false;
    bitmap_cache_.clear();
    br_disc_.Reset();
    br_center_.Reset();
    br_line_.Reset();
    br_gold_.Reset();
    br_text_.Reset();
    br_sub_.Reset();
    br_pill_.Reset();
    br_hi_.Reset();
    br_hi_edge_.Reset();
    br_cat_.Reset();
    br_fill_.Reset();
    br_cd_veil_.Reset();
    br_ptr_subtle_.Reset();
    br_ptr_glow_.Reset();
    rt_.Reset();

    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(d2d_factory_->CreateDCRenderTarget(&props, &rt_))) {
        return false;
    }

    const auto transparent = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f);
    if (FAILED(rt_->CreateSolidColorBrush(transparent, &br_disc_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_center_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_line_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_gold_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_text_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_sub_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_pill_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_hi_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_hi_edge_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_cat_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_fill_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_cd_veil_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_ptr_subtle_)) ||
        FAILED(rt_->CreateSolidColorBrush(transparent, &br_ptr_glow_))) {
        rt_.Reset();
        return false;
    }
    return true;
}

ID2D1PathGeometry* WheelOverlay::GetOrCreateWedgeGeometry(int n, int active,
                                                          float cx, float cy,
                                                          float inner_r, float outer_r) {
    if (!d2d_factory_ || n <= 1 || active < 0 || active >= n) return nullptr;
    if (cached_wedge_ &&
        cached_wedge_n_ == n &&
        cached_wedge_active_ == active &&
        cached_wedge_cx_ == cx &&
        cached_wedge_cy_ == cy) {
        return cached_wedge_.Get();
    }

    cached_wedge_.Reset();
    cached_wedge_n_ = 0;
    cached_wedge_active_ = -1;

    const double span = (2.0 * kPi) / static_cast<double>(n);
    const double mid = active * span - kPi * 0.5;
    const double a0 = mid - span * 0.5;
    const double a1 = mid + span * 0.5;
    const D2D1_ARC_SIZE arc_sz = (span > kPi) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;

    Microsoft::WRL::ComPtr<ID2D1PathGeometry> wedge;
    if (FAILED(d2d_factory_->CreatePathGeometry(&wedge))) return nullptr;
    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(wedge->Open(&sink))) return nullptr;

    const D2D1_POINT_2F p_in0{cx + inner_r * static_cast<float>(std::cos(a0)),
                              cy + inner_r * static_cast<float>(std::sin(a0))};
    const D2D1_POINT_2F p_out0{cx + outer_r * static_cast<float>(std::cos(a0)),
                               cy + outer_r * static_cast<float>(std::sin(a0))};
    const D2D1_POINT_2F p_out1{cx + outer_r * static_cast<float>(std::cos(a1)),
                               cy + outer_r * static_cast<float>(std::sin(a1))};
    const D2D1_POINT_2F p_in1{cx + inner_r * static_cast<float>(std::cos(a1)),
                              cy + inner_r * static_cast<float>(std::sin(a1))};

    sink->BeginFigure(p_in0, D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(p_out0);
    sink->AddArc(D2D1::ArcSegment(p_out1, D2D1::SizeF(outer_r, outer_r), 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, arc_sz));
    sink->AddLine(p_in1);
    sink->AddArc(D2D1::ArcSegment(p_in0, D2D1::SizeF(inner_r, inner_r), 0.0f,
                                  D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, arc_sz));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return nullptr;

    cached_wedge_ = std::move(wedge);
    cached_wedge_n_ = n;
    cached_wedge_active_ = active;
    cached_wedge_cx_ = cx;
    cached_wedge_cy_ = cy;
    return cached_wedge_.Get();
}

void WheelOverlay::ClearBitmapCache() {
    bitmap_cache_.clear();
}

uint64_t WheelOverlay::ComputeIconSignature(const BgraImage& img) {
    if (img.Empty()) return 0;
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    mix(static_cast<uint64_t>(img.width));
    mix(static_cast<uint64_t>(img.height));
    const size_t nbytes = img.bgra.size();
    const size_t step = std::max<size_t>(4u, (nbytes / 64u) & ~size_t(3u));
    for (size_t i = 0; i + 4u <= nbytes; i += step) {
        uint32_t px = 0;
        std::memcpy(&px, img.bgra.data() + i, 4u);
        mix(px);
    }
    return h ? h : 1ull;
}

ID2D1Bitmap* WheelOverlay::GetOrCreateIconBitmap(const std::string& key, const BgraImage& img) {
    if (!rt_ || img.Empty()) return nullptr;
    const uint64_t sig = ComputeIconSignature(img);
    const std::string cache_key = key.empty() ? ("anon_" + std::to_string(sig)) : key;

    auto it = bitmap_cache_.find(cache_key);
    if (it != bitmap_cache_.end() && it->second.sig == sig && it->second.bmp) {
        return it->second.bmp.Get();
    }

    if (bitmap_cache_.size() >= 192) {
        bitmap_cache_.clear();
    }

    Microsoft::WRL::ComPtr<ID2D1Bitmap> bmp;
    const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    if (FAILED(rt_->CreateBitmap(
            D2D1::SizeU(static_cast<UINT32>(img.width), static_cast<UINT32>(img.height)),
            img.bgra.data(), static_cast<UINT32>(img.width * 4), bp, &bmp))) {
        return nullptr;
    }
    ID2D1Bitmap* raw = bmp.Get();
    bitmap_cache_[cache_key] = CachedIconBitmap{sig, std::move(bmp)};
    return raw;
}

void WheelOverlay::ReleaseBackbuffer() {
    if (mem_dc_) {
        if (old_bmp_) {
            SelectObject(mem_dc_, old_bmp_);
            old_bmp_ = nullptr;
        }
        if (dib_) {
            DeleteObject(dib_);
            dib_ = nullptr;
        }
        DeleteDC(mem_dc_);
        mem_dc_ = nullptr;
    }
    dib_bits_ = nullptr;
}

bool WheelOverlay::EnsureBackbuffer(int width, int height) {
    if (mem_dc_ && dib_ && win_w_ == width && win_h_ == height) return true;
    ReleaseBackbuffer();

    win_w_ = std::max(320, width);
    win_h_ = std::max(320, height);

    HDC screen_dc = GetDC(nullptr);
    mem_dc_ = CreateCompatibleDC(screen_dc);
    ReleaseDC(nullptr, screen_dc);
    if (!mem_dc_) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = win_w_;
    bmi.bmiHeader.biHeight = -win_h_;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    dib_ = CreateDIBSection(mem_dc_, &bmi, DIB_RGB_COLORS, &dib_bits_, nullptr, 0);
    if (!dib_ || !dib_bits_) {
        ReleaseBackbuffer();
        return false;
    }
    old_bmp_ = SelectObject(mem_dc_, dib_);
    return true;
}

void WheelOverlay::CenterOnMonitorOf(HWND ref_wnd, float user_scale) {
    RECT target_rc{};
    bool got_rect = false;

    if (ref_wnd && IsWindow(ref_wnd) && !IsIconic(ref_wnd)) {
        RECT cli{};
        if (GetClientRect(ref_wnd, &cli) && (cli.right - cli.left) >= 320 && (cli.bottom - cli.top) >= 240) {
            POINT tl{cli.left, cli.top};
            POINT br{cli.right, cli.bottom};
            if (ClientToScreen(ref_wnd, &tl) && ClientToScreen(ref_wnd, &br)) {
                target_rc = {tl.x, tl.y, br.x, br.y};
                got_rect = true;
            }
        }
    }

    if (!got_rect) {
        HMONITOR mon = ref_wnd
                           ? MonitorFromWindow(ref_wnd, MONITOR_DEFAULTTONEAREST)
                           : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (!mon || !GetMonitorInfoW(mon, &mi)) return;
        target_rc = mi.rcMonitor;
    }

    const int ref_w = target_rc.right - target_rc.left;
    const int ref_h = target_rc.bottom - target_rc.top;
    const float clamped_scale = std::clamp(user_scale, 0.65f, 1.60f);
    const int side = std::clamp(
        static_cast<int>(std::min(ref_w, ref_h) * 0.48f * clamped_scale), 420, 1280);
    const int next_x = target_rc.left + (ref_w - side) / 2;
    const int next_y = target_rc.top + (ref_h - side) / 2;

    if (mem_dc_ && dib_ && dib_bits_ && win_w_ == side && win_h_ == side &&
        win_x_ == next_x && win_y_ == next_y) {
        return;
    }

    EnsureBackbuffer(side, side);
    win_x_ = next_x;
    win_y_ = next_y;
    geometry_dirty_ = true;
}

bool WheelOverlay::OverlapsHudRoi(HWND ref_wnd, float width_ratio, float height_ratio) const {
    if (!wheel_painted_ || win_w_ <= 0 || win_h_ <= 0) return false;
    HMONITOR mon = ref_wnd
                       ? MonitorFromWindow(ref_wnd, MONITOR_DEFAULTTONEAREST)
                       : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return false;

    RECT base = mi.rcMonitor;
    if (ref_wnd && IsWindow(ref_wnd)) {
        RECT cli{};
        POINT tl{0, 0};
        if (GetClientRect(ref_wnd, &cli) && cli.right > cli.left && cli.bottom > cli.top &&
            ClientToScreen(ref_wnd, &tl)) {
            RECT cli_screen{tl.x, tl.y, tl.x + (cli.right - cli.left), tl.y + (cli.bottom - cli.top)};
            RECT inter{};
            if (IntersectRect(&inter, &cli_screen, &mi.rcMonitor)) base = inter;
        } else {
            RECT wnd_rect{};
            if (GetWindowRect(ref_wnd, &wnd_rect)) {
                RECT inter{};
                if (IntersectRect(&inter, &wnd_rect, &mi.rcMonitor)) base = inter;
            }
        }
    }
    const int base_w = std::max<int>(1, static_cast<int>(base.right - base.left));
    const int base_h = std::max<int>(1, static_cast<int>(base.bottom - base.top));
    const RECT roi{
        base.left,
        base.top,
        base.left + std::clamp<int>(static_cast<int>(base_w * width_ratio), std::min(64, base_w), base_w),
        base.top + std::clamp<int>(static_cast<int>(base_h * height_ratio), std::min(64, base_h), base_h),
    };
    const RECT wheel_rc{win_x_, win_y_, win_x_ + win_w_, win_y_ + win_h_};
    RECT overlap{};
    return IntersectRect(&overlap, &roi, &wheel_rc) != FALSE;
}

D2D1_COLOR_F WheelOverlay::CategoryAccent(StratagemColor c, float alpha) const {
    switch (c) {
        case StratagemColor::Red:    return D2D1::ColorF(0.95f, 0.34f, 0.28f, alpha);
        case StratagemColor::Blue:   return D2D1::ColorF(0.28f, 0.72f, 0.96f, alpha);
        case StratagemColor::Green:  return D2D1::ColorF(0.32f, 0.85f, 0.46f, alpha);
        case StratagemColor::Yellow: return D2D1::ColorF(0.98f, 0.82f, 0.22f, alpha);
        default:                     return D2D1::ColorF(0.82f, 0.86f, 0.90f, alpha);
    }
}

bool WheelOverlay::CommitLayeredSurface(bool ensure_shown, BYTE const_alpha) {
    if (!hwnd_ || !mem_dc_) return false;

    POINT pt_dst{win_x_, win_y_};
    SIZE sz{win_w_, win_h_};
    POINT pt_src{0, 0};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = const_alpha;
    bf.AlphaFormat = AC_SRC_ALPHA;

    // Win32 UpdateLayeredWindow REQUIRES psize != nullptr whenever hdcSrc != nullptr
    // (passing psize == nullptr with a non-null hdcSrc fails with ERROR_INVALID_PARAMETER).
    // Omit pptDst when position hasn't changed to avoid redundant move notifications.
    const bool update_pos = geometry_dirty_ || !hwnd_shown_;
    BOOL ok = UpdateLayeredWindow(hwnd_, nullptr,
                                  update_pos ? &pt_dst : nullptr,
                                  &sz,
                                  mem_dc_, &pt_src, 0, &bf, ULW_ALPHA);
    if (!ok && !update_pos) {
        ok = UpdateLayeredWindow(hwnd_, nullptr, &pt_dst, &sz, mem_dc_, &pt_src, 0, &bf, ULW_ALPHA);
    }
    if (!ok) {
        last_ulw_error_ = GetLastError();
        return false;
    }
    last_ulw_error_ = 0;
    geometry_dirty_ = false;

    if (ensure_shown && !hwnd_shown_) {
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_SHOWWINDOW);
        hwnd_shown_ = true;
    }
    return true;
}

bool WheelOverlay::CommitTransparentStandby(bool ensure_shown) {
    if (!hwnd_ || !mem_dc_ || !dib_bits_ || win_w_ <= 0 || win_h_ <= 0) return false;

    // When already shown with unchanged geometry, set SourceConstantAlpha=0 directly (hdcSrc=nullptr).
    // This keeps WS_VISIBLE & HWND_TOPMOST intact (no ShowWindow/SetWindowPos) while letting Win11 DWM
    // return the game to full-speed Hardware Independent Flip / 160Hz VRR/FreeSync when wheel is idle.
    if (hwnd_shown_ && !geometry_dirty_) {
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 0;
        bf.AlphaFormat = AC_SRC_ALPHA;
        if (UpdateLayeredWindow(hwnd_, nullptr, nullptr, nullptr, nullptr, nullptr, 0, &bf, ULW_ALPHA)) {
            last_ulw_error_ = 0;
            wheel_painted_ = false;
            return true;
        }
        last_ulw_error_ = GetLastError();
    }

    GdiFlush();
    const size_t px_count = static_cast<size_t>(win_w_) * static_cast<size_t>(win_h_);
    std::memset(dib_bits_, 0, px_count * 4u);

    if (!CommitLayeredSurface(ensure_shown, 0)) return false;
    wheel_painted_ = false;
    return true;
}

bool WheelOverlay::ArmStandby(HWND ref_wnd, float user_scale) {
    if (!hwnd_) return false;
    CenterOnMonitorOf(ref_wnd, user_scale);
    if (!hwnd_shown_ || wheel_painted_ || geometry_dirty_) {
        return CommitTransparentStandby(true);
    }
    return true;
}

bool WheelOverlay::ClearToTransparent() {
    if (!hwnd_ || !hwnd_shown_) {
        wheel_painted_ = false;
        return true;
    }
    if (!wheel_painted_ && !geometry_dirty_) return true;
    return CommitTransparentStandby(false);
}

void WheelOverlay::Hide() {
    if (hwnd_ && hwnd_shown_) {
        ShowWindow(hwnd_, SW_HIDE);
        hwnd_shown_ = false;
    }
    wheel_painted_ = false;
}

bool WheelOverlay::Render(const WheelRenderState& state) {
    if (!hwnd_ || !mem_dc_) return false;
    if (!state.visible) {
        return ClearToTransparent();
    }
    if (!rt_ && !CreateRenderTargetAndBrushes()) return false;

    constexpr float kVirt = 640.0f;
    const float ui_scale = static_cast<float>(win_w_) / kVirt;
    const float alpha = std::clamp(state.opacity, 0.35f, 1.0f);
    const float cx = kVirt * 0.5f;
    const float cy = kVirt * 0.51f;
    const float outer_r = 252.0f;
    const float inner_r = 92.0f;

    const bool is_en = IsEnglish(state.language);
    static const std::vector<WheelItem> kEmptyItems;
    const auto& items = state.items ? *state.items : kEmptyItems;
    const int n = static_cast<int>(items.size());
    const int active = (state.math.sector >= 0 && state.math.sector < n) ? state.math.sector : -1;
    const bool active_on_cd = (active >= 0 && items[active].on_cooldown);

    IDWriteTextFormat* center_title_fmt = is_en ? font_center_title_en_.Get() : font_center_title_.Get();
    IDWriteTextFormat* sector_fmt =
        (n >= 9)
            ? (is_en ? font_sector_en_compact_.Get() : font_sector_compact_.Get())
            : (is_en ? font_sector_en_.Get() : font_sector_.Get());
    IDWriteTextFormat* badge_fmt = is_en ? font_badge_en_.Get() : font_badge_.Get();

    const float max_r = std::max(40.0f, state.max_radius_px);
    const float norm_r = std::clamp(state.math.radius / max_r, 0.0f, 1.0f);
    float dir_x = 0.0f;
    float dir_y = 0.0f;
    if (norm_r > 0.04f) {
        const float vec_len = std::hypot(state.math.vec_x, state.math.vec_y);
        if (vec_len > 1e-3f) {
            dir_x = state.math.vec_x / vec_len;
            dir_y = state.math.vec_y / vec_len;
        } else {
            dir_x = std::sin(state.math.angle_rad);
            dir_y = -std::cos(state.math.angle_rad);
        }
    }

    RECT bind_rc{0, 0, win_w_, win_h_};
    bool draw_ok = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!rt_ && !CreateRenderTargetAndBrushes()) return false;
        if (FAILED(rt_->BindDC(mem_dc_, &bind_rc))) return false;

        rt_->BeginDraw();
        rt_->SetTransform(D2D1::Matrix3x2F::Identity());
        rt_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        rt_->SetTransform(D2D1::Matrix3x2F::Scale(ui_scale, ui_scale));

        br_disc_->SetColor(D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.80f * alpha));
        br_center_->SetColor(D2D1::ColorF(0.04f, 0.05f, 0.08f, 0.92f * alpha));
        br_line_->SetColor(D2D1::ColorF(0.75f, 0.80f, 0.88f, 0.32f * alpha));
        br_gold_->SetColor(D2D1::ColorF(1.00f, 0.84f, 0.16f, 0.98f * alpha));
        br_text_->SetColor(D2D1::ColorF(0.96f, 0.98f, 1.00f, 0.98f * alpha));
        br_sub_->SetColor(D2D1::ColorF(0.72f, 0.78f, 0.85f, 0.90f * alpha));
        br_pill_->SetColor(D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.86f * alpha));
        br_cd_veil_->SetColor(D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.62f * alpha));

        // Main outer tactical disc
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), outer_r, outer_r), br_disc_.Get());

        if (n > 0) {
            const double span = (2.0 * kPi) / static_cast<double>(n);

            // Highlight active sector wedge (muted grey if hovering a cooldown placeholder)
            if (active >= 0) {
                if (active_on_cd) {
                    br_hi_->SetColor(D2D1::ColorF(0.45f, 0.50f, 0.58f, 0.18f * alpha));
                    br_hi_edge_->SetColor(D2D1::ColorF(0.55f, 0.60f, 0.68f, 0.55f * alpha));
                } else {
                    br_hi_->SetColor(CategoryAccent(items[active].color, 0.34f * alpha));
                    br_hi_edge_->SetColor(CategoryAccent(items[active].color, 0.96f * alpha));
                }

                if (n == 1) {
                    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), outer_r, outer_r), br_hi_.Get());
                    rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), outer_r, outer_r), br_hi_edge_.Get(), 3.0f);
                } else if (ID2D1PathGeometry* wedge = GetOrCreateWedgeGeometry(n, active, cx, cy, inner_r, outer_r)) {
                    rt_->FillGeometry(wedge, br_hi_.Get());
                    rt_->DrawGeometry(wedge, br_hi_edge_.Get(), active_on_cd ? 1.8f : 2.8f);
                }
            }

            // Sector dividers
            if (n > 1) {
                for (int i = 0; i < n; ++i) {
                    const double edge = (i - 0.5) * span - kPi * 0.5;
                    const D2D1_POINT_2F p0{cx + inner_r * static_cast<float>(std::cos(edge)),
                                           cy + inner_r * static_cast<float>(std::sin(edge))};
                    const D2D1_POINT_2F p1{cx + outer_r * static_cast<float>(std::cos(edge)),
                                           cy + outer_r * static_cast<float>(std::sin(edge))};
                    rt_->DrawLine(p0, p1, br_line_.Get(), 1.3f);
                }
            }

            // Sector icons and compact labels
            const float item_r = (n <= 6) ? 174.0f : 182.0f;
            const float icon_sz = (n <= 6) ? 62.0f : ((n <= 8) ? 54.0f : ((n <= 10) ? 46.0f : 42.0f));

            for (int i = 0; i < n; ++i) {
                const auto& item = items[i];
                const bool cd = item.on_cooldown;
                const double mid = (n == 1) ? (-kPi * 0.5) : (i * span - kPi * 0.5);
                const float ix = cx + item_r * static_cast<float>(std::cos(mid));
                const float iy = cy + item_r * static_cast<float>(std::sin(mid));
                const float box_y = iy - (is_en ? 12.0f : 10.0f);
                const D2D1_RECT_F icon_rc = D2D1::RectF(
                    ix - icon_sz * 0.5f, box_y - icon_sz * 0.5f,
                    ix + icon_sz * 0.5f, box_y + icon_sz * 0.5f);

                if (cd) {
                    br_cat_->SetColor(D2D1::ColorF(0.50f, 0.54f, 0.62f, 0.42f * alpha));
                } else {
                    br_cat_->SetColor(CategoryAccent(item.color, (i == active ? 1.0f : 0.78f) * alpha));
                }

                if (!item.icon.Empty()) {
                    if (ID2D1Bitmap* bmp = GetOrCreateIconBitmap(item.stratagem_id, item.icon)) {
                        const float bmp_alpha = cd ? (0.28f * alpha) : ((i == active) ? 1.0f : (0.90f * alpha));
                        rt_->DrawBitmap(bmp, icon_rc, bmp_alpha);
                    }
                    if (cd) {
                        rt_->FillRectangle(icon_rc, br_cd_veil_.Get());
                    }
                    rt_->DrawRectangle(icon_rc, br_cat_.Get(), (!cd && i == active) ? 2.6f : 1.4f);
                } else {
                    // Tactical fallback badge when icon isn't cached yet
                    if (cd) {
                        br_fill_->SetColor(D2D1::ColorF(0.28f, 0.32f, 0.38f, 0.16f * alpha));
                    } else {
                        br_fill_->SetColor(CategoryAccent(item.color, 0.22f * alpha));
                    }
                    const auto rrc = D2D1::RoundedRect(icon_rc, 6.0f, 6.0f);
                    rt_->FillRoundedRectangle(rrc, br_fill_.Get());
                    rt_->DrawRoundedRectangle(rrc, br_cat_.Get(), (!cd && i == active) ? 2.6f : 1.6f);
                    if (!cd) {
                        wchar_t num_buf[8];
                        std::swprintf(num_buf, 8, L"#%d", i + 1);
                        rt_->DrawTextW(num_buf, static_cast<UINT32>(wcslen(num_buf)), font_center_title_.Get(),
                                       icon_rc, br_text_.Get());
                    }
                }

                if (cd) {
                    const wchar_t* cd_lbl = is_en ? L"CD" : L"冷却";
                    rt_->DrawTextW(cd_lbl, static_cast<UINT32>(wcslen(cd_lbl)), badge_fmt, icon_rc, br_sub_.Get());
                }

                const std::wstring raw_name = Utf8ToWide(item.LocalizedName(state.language));
                const size_t max_sector_chars = is_en
                                                    ? ((n <= 6) ? 24u : ((n <= 8) ? 20u : ((n <= 10) ? 14u : 12u)))
                                                    : ((n <= 8) ? 8u : ((n <= 10) ? 6u : 5u));
                const std::wstring short_name = TruncateWide(raw_name, max_sector_chars);
                const float lbl_half_w = (n <= 8)
                                             ? (is_en ? 58.0f : 54.0f)
                                             : ((n <= 10) ? (is_en ? 47.0f : 46.0f)
                                                          : (is_en ? 42.0f : 41.0f));
                const float lbl_h = is_en ? ((n >= 9) ? 23.0f : 26.0f) : ((n >= 9) ? 20.0f : 22.0f);
                const D2D1_RECT_F lbl_rc = D2D1::RectF(ix - lbl_half_w, box_y + icon_sz * 0.5f + 2.0f,
                                                       ix + lbl_half_w, box_y + icon_sz * 0.5f + 2.0f + lbl_h);
                ID2D1SolidColorBrush* lbl_br = cd ? br_sub_.Get() : ((i == active) ? br_gold_.Get() : br_text_.Get());
                rt_->DrawTextW(short_name.c_str(), static_cast<UINT32>(short_name.size()),
                               sector_fmt, lbl_rc, lbl_br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        // Outer & center rings
        rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), outer_r, outer_r), br_line_.Get(), 2.0f);
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), inner_r, inner_r), br_center_.Get());
        rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), inner_r, inner_r),
                         (active >= 0 && !active_on_cd) ? br_gold_.Get() : br_line_.Get(), 2.2f);

        // Very subtle radial trace drawn UNDERNEATH center text so title & arrows stay 100% crisp.
        if (norm_r > 0.04f) {
            if (active_on_cd) {
                br_ptr_subtle_->SetColor(D2D1::ColorF(0.72f, 0.78f, 0.85f, 0.18f * alpha));
            } else {
                br_ptr_subtle_->SetColor(D2D1::ColorF(1.00f, 0.84f, 0.16f, 0.18f * alpha));
            }
            const float trace_r = (active >= 0) ? inner_r : (inner_r * norm_r);
            rt_->DrawLine(D2D1::Point2F(cx, cy),
                          D2D1::Point2F(cx + dir_x * trace_r, cy + dir_y * trace_r),
                          br_ptr_subtle_.Get(), 1.8f);
        }

        // Center content: selected stratagem name + arrows OR cooldown / deadzone / scanning state
        if (n == 0) {
            const wchar_t* msg = is_en ? L"Scanning\nHUD..." : L"正在识别\n战备栏...";
            rt_->DrawTextW(msg, static_cast<UINT32>(wcslen(msg)), center_title_fmt,
                           D2D1::RectF(cx - 80.0f, cy - 35.0f, cx + 80.0f, cy + 35.0f), br_sub_.Get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        } else if (active < 0) {
            const wchar_t* default_msg = is_en ? L"Move to select\nRelease to cancel" : L"滑动选择战备\n松手取消";
            const wchar_t* msg = state.deadzone_hint.empty() ? default_msg : state.deadzone_hint.c_str();
            const UINT32 msg_len = state.deadzone_hint.empty()
                                       ? static_cast<UINT32>(wcslen(default_msg))
                                       : static_cast<UINT32>(state.deadzone_hint.size());
            rt_->DrawTextW(msg, msg_len, is_en ? badge_fmt : font_sector_.Get(),
                           D2D1::RectF(cx - 80.0f, cy - 34.0f, cx + 80.0f, cy + 34.0f), br_sub_.Get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        } else {
            const auto& sel = items[active];
            const std::wstring name_w = TruncateWide(Utf8ToWide(sel.LocalizedName(state.language)), is_en ? 34u : 11u);
            const D2D1_RECT_F title_rc = is_en
                ? D2D1::RectF(cx - 78.0f, cy - 58.0f, cx + 78.0f, cy - 10.0f)
                : D2D1::RectF(cx - 82.0f, cy - 52.0f, cx + 82.0f, cy - 10.0f);

            if (sel.on_cooldown) {
                rt_->DrawTextW(name_w.c_str(), static_cast<UINT32>(name_w.size()), center_title_fmt,
                               title_rc, br_sub_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                const wchar_t* cd_msg = is_en ? L"On Cooldown" : L"冷却中 / 不可用";
                rt_->DrawTextW(cd_msg, static_cast<UINT32>(wcslen(cd_msg)),
                               is_en ? font_sector_en_.Get() : font_sector_.Get(),
                               D2D1::RectF(cx - 84.0f, cy - 4.0f, cx + 84.0f, cy + 28.0f), br_sub_.Get(),
                               D2D1_DRAW_TEXT_OPTIONS_CLIP);
                const wchar_t* cd_sub = is_en ? L"Slot pinned" : L"固定扇区占位";
                rt_->DrawTextW(cd_sub, static_cast<UINT32>(wcslen(cd_sub)), badge_fmt,
                               D2D1::RectF(cx - 75.0f, cy + 26.0f, cx + 75.0f, cy + 52.0f), br_sub_.Get(),
                               D2D1_DRAW_TEXT_OPTIONS_CLIP);
            } else {
                const std::wstring arrows_w = Utf8ToWide(CodeToArrowsUtf8(sel.code));
                IDWriteTextFormat* code_fmt =
                    (sel.code.size() >= 7u) ? font_center_code_compact_.Get() : font_center_code_.Get();
                const wchar_t* tag = is_en
                    ? (sel.unknown_new ? L"Live / New" : (sel.fuzzy_repaired ? L"Auto-repaired" : L"DB Verified"))
                    : (sel.unknown_new ? L"实时直出" : (sel.fuzzy_repaired ? L"库纠偏校验" : L"双向校验"));

                rt_->DrawTextW(name_w.c_str(), static_cast<UINT32>(name_w.size()), center_title_fmt,
                               title_rc, br_text_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                rt_->DrawTextW(arrows_w.c_str(), static_cast<UINT32>(arrows_w.size()), code_fmt,
                               D2D1::RectF(cx - 86.0f, cy - 10.0f, cx + 86.0f, cy + 26.0f), br_gold_.Get(),
                               D2D1_DRAW_TEXT_OPTIONS_CLIP);
                rt_->DrawTextW(tag, static_cast<UINT32>(wcslen(tag)), badge_fmt,
                               D2D1::RectF(cx - 75.0f, cy + 26.0f, cx + 75.0f, cy + 52.0f), br_sub_.Get(),
                               D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        // Crisp glowing directional dot + mini outward chevron on inner ring perimeter (unobstructed center).
        if (norm_r > 0.04f) {
            const float ring_x = cx + dir_x * inner_r;
            const float ring_y = cy + dir_y * inner_r;
            const float perp_x = -dir_y;
            const float perp_y = dir_x;
            ID2D1SolidColorBrush* ptr_br = active_on_cd ? br_sub_.Get() : br_gold_.Get();

            if (active_on_cd) {
                br_ptr_glow_->SetColor(D2D1::ColorF(0.72f, 0.78f, 0.85f, 0.24f * alpha));
            } else {
                br_ptr_glow_->SetColor(D2D1::ColorF(1.00f, 0.84f, 0.16f, (active >= 0 ? 0.34f : 0.22f) * alpha));
            }
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ring_x, ring_y), 8.5f, 8.5f), br_ptr_glow_.Get());
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ring_x, ring_y), 4.4f, 4.4f), ptr_br);
            if (active >= 0 && !active_on_cd) {
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ring_x, ring_y), 1.8f, 1.8f), br_text_.Get());
            }

            const D2D1_POINT_2F tip{cx + dir_x * (inner_r + 12.5f), cy + dir_y * (inner_r + 12.5f)};
            const D2D1_POINT_2F wing_l{
                cx + dir_x * (inner_r + 5.5f) + perp_x * 5.2f,
                cy + dir_y * (inner_r + 5.5f) + perp_y * 5.2f,
            };
            const D2D1_POINT_2F wing_r{
                cx + dir_x * (inner_r + 5.5f) - perp_x * 5.2f,
                cy + dir_y * (inner_r + 5.5f) - perp_y * 5.2f,
            };
            rt_->DrawLine(wing_l, tip, ptr_br, 2.2f);
            rt_->DrawLine(wing_r, tip, ptr_br, 2.2f);
        }

        // Top compact mode badge
        if (!state.mode_badge.empty()) {
            const auto pill = D2D1::RoundedRect(D2D1::RectF(cx - 175.0f, 10.0f, cx + 175.0f, 38.0f), 12.0f, 12.0f);
            rt_->FillRoundedRectangle(pill, br_pill_.Get());
            rt_->DrawRoundedRectangle(pill, br_line_.Get(), 1.0f);
            rt_->DrawTextW(state.mode_badge.c_str(), static_cast<UINT32>(state.mode_badge.size()),
                           badge_fmt, D2D1::RectF(cx - 170.0f, 10.0f, cx + 170.0f, 38.0f), br_sub_.Get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Bottom hint pill
        if (!state.hint_text.empty()) {
            const auto pill = D2D1::RoundedRect(D2D1::RectF(cx - 180.0f, kVirt - 38.0f, cx + 180.0f, kVirt - 10.0f), 12.0f, 12.0f);
            rt_->FillRoundedRectangle(pill, br_pill_.Get());
            rt_->DrawRoundedRectangle(pill, br_line_.Get(), 1.0f);
            rt_->DrawTextW(state.hint_text.c_str(), static_cast<UINT32>(state.hint_text.size()),
                           badge_fmt, D2D1::RectF(cx - 175.0f, kVirt - 38.0f, cx + 175.0f, kVirt - 10.0f), br_sub_.Get(),
                           D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        const HRESULT end_hr = rt_->EndDraw();
        if (SUCCEEDED(end_hr)) {
            draw_ok = true;
            break;
        }
        if (end_hr == D2DERR_RECREATE_TARGET) {
            if (!CreateRenderTargetAndBrushes()) return false;
            continue;
        }
        return false;
    }
    if (!draw_ok) return false;

    const bool waking_from_standby = !wheel_painted_;
    const bool was_shown = hwnd_shown_;
    if (!CommitLayeredSurface(true, 255)) return false;
    if (waking_from_standby && was_shown) {
        // Re-assert TOPMOST once when waking from transparent standby so Steam/Discord/game overlays cannot bury the wheel.
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    }
    wheel_painted_ = true;
    return true;
}

void WheelOverlay::Shutdown() {
    Hide();
    bitmap_cache_.clear();
    cached_wedge_.Reset();
    cached_wedge_n_ = 0;
    cached_wedge_active_ = -1;
    br_disc_.Reset();
    br_center_.Reset();
    br_line_.Reset();
    br_gold_.Reset();
    br_text_.Reset();
    br_sub_.Reset();
    br_pill_.Reset();
    br_hi_.Reset();
    br_hi_edge_.Reset();
    br_cat_.Reset();
    br_fill_.Reset();
    br_cd_veil_.Reset();
    br_ptr_subtle_.Reset();
    br_ptr_glow_.Reset();
    ReleaseBackbuffer();
    rt_.Reset();
    font_center_title_.Reset();
    font_center_title_en_.Reset();
    font_center_code_.Reset();
    font_center_code_compact_.Reset();
    font_sector_.Reset();
    font_sector_compact_.Reset();
    font_sector_en_.Reset();
    font_sector_en_compact_.Reset();
    font_badge_.Reset();
    font_badge_en_.Reset();
    dwrite_factory_.Reset();
    d2d_factory_.Reset();
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (class_registered_ && hinst_) {
        UnregisterClassW(kWheelClassName, hinst_);
        class_registered_ = false;
    }
}

}  // namespace hd2
