#include "status_banner_overlay.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hd2 {

namespace {

constexpr wchar_t kStatusBannerClassName[] = L"HD2StratagemStatusBannerOverlayWnd";
#ifndef WDA_EXCLUDEFROMCAPTURE
constexpr DWORD kWdaExcludeFromCapture = 0x00000011u;
#else
constexpr DWORD kWdaExcludeFromCapture = WDA_EXCLUDEFROMCAPTURE;
#endif

D2D1_COLOR_F AccentColorFor(StatusBannerTone tone, float alpha) {
    switch (tone) {
        case StatusBannerTone::Success:
            return D2D1::ColorF(74.0f / 255.0f, 222.0f / 255.0f, 128.0f / 255.0f, alpha);  // #4ADE80
        case StatusBannerTone::Warning:
            return D2D1::ColorF(251.0f / 255.0f, 146.0f / 255.0f, 60.0f / 255.0f, alpha);  // #FB923C
        case StatusBannerTone::Active:
        default:
            return D2D1::ColorF(250.0f / 255.0f, 204.0f / 255.0f, 21.0f / 255.0f, alpha);  // #FACC15
    }
}

RECT ResolveTargetRect(HWND ref_wnd) {
    RECT rc{};
    if (ref_wnd && ::IsWindow(ref_wnd) && !::IsIconic(ref_wnd)) {
        RECT cli{};
        if (::GetClientRect(ref_wnd, &cli) &&
            (cli.right - cli.left) >= 320 &&
            (cli.bottom - cli.top) >= 240) {
            POINT tl{cli.left, cli.top};
            POINT br{cli.right, cli.bottom};
            if (::ClientToScreen(ref_wnd, &tl) && ::ClientToScreen(ref_wnd, &br)) {
                return RECT{tl.x, tl.y, br.x, br.y};
            }
        }
    }

    HMONITOR mon = (ref_wnd && ::IsWindow(ref_wnd))
                       ? ::MonitorFromWindow(ref_wnd, MONITOR_DEFAULTTONEAREST)
                       : ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && ::GetMonitorInfoW(mon, &mi)) {
        return mi.rcMonitor;
    }
    return RECT{0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
}

}  // namespace

StatusBannerOverlay::~StatusBannerOverlay() {
    Shutdown();
}

LRESULT CALLBACK StatusBannerOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        default:
            return ::DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool StatusBannerOverlay::CreateRenderTarget() {
    if (!d2d_factory_) return false;
    rt_.Reset();
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    return SUCCEEDED(d2d_factory_->CreateDCRenderTarget(&props, &rt_));
}

bool StatusBannerOverlay::Initialize(HINSTANCE hinst, std::string& err_out) {
    hinst_ = hinst;

    if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_factory_.GetAddressOf()))) {
        err_out = "StatusBanner D2D1CreateFactory failed";
        return false;
    }
    if (FAILED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                     reinterpret_cast<IUnknown**>(dwrite_factory_.GetAddressOf())))) {
        err_out = "StatusBanner DWriteCreateFactory failed";
        Shutdown();
        return false;
    }

    if (!CreateRenderTarget()) {
        err_out = "StatusBanner CreateDCRenderTarget failed";
        Shutdown();
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &StatusBannerOverlay::WndProc;
    wc.hInstance = hinst_;
    wc.lpszClassName = kStatusBannerClassName;
    if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        err_out = "RegisterClassExW for status banner failed";
        Shutdown();
        return false;
    }
    class_registered_ = true;

    const DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
                     WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    hwnd_ = ::CreateWindowExW(ex, kStatusBannerClassName, L"HD2 Auto-Equip Status Banner", WS_POPUP,
                              0, 0, 520, 86, nullptr, nullptr, hinst_, nullptr);
    if (!hwnd_) {
        err_out = "CreateWindowExW for status banner failed";
        Shutdown();
        return false;
    }

    // Best-effort exclusion from desktop capture (Win10 2004+ / Win11) so GDI/DXGI screen capture
    // during Auto-Equip never sees this visual HUD banner even if overlapping.
    ::SetWindowDisplayAffinity(hwnd_, kWdaExcludeFromCapture);
    return true;
}

void StatusBannerOverlay::Shutdown() {
    Hide();
    ReleaseBackbuffer();
    fmt_title_.Reset();
    fmt_badge_.Reset();
    fmt_detail_.Reset();
    fmt_hint_.Reset();
    rt_.Reset();
    dwrite_factory_.Reset();
    d2d_factory_.Reset();
    if (hwnd_) {
        ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (class_registered_ && hinst_) {
        ::UnregisterClassW(kStatusBannerClassName, hinst_);
        class_registered_ = false;
    }
}

bool StatusBannerOverlay::EnsureBackbuffer(int width, int height) {
    if (width <= 0 || height <= 0) return false;
    if (mem_dc_ && dib_ && dib_bits_ && width_ == width && height_ == height) {
        return true;
    }
    ReleaseBackbuffer();

    HDC screen_dc = ::GetDC(nullptr);
    mem_dc_ = ::CreateCompatibleDC(screen_dc);
    ::ReleaseDC(nullptr, screen_dc);
    if (!mem_dc_) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    dib_ = ::CreateDIBSection(mem_dc_, &bmi, DIB_RGB_COLORS, &dib_bits_, nullptr, 0);
    if (!dib_ || !dib_bits_) {
        ReleaseBackbuffer();
        return false;
    }
    old_bmp_ = ::SelectObject(mem_dc_, dib_);
    width_ = width;
    height_ = height;
    return true;
}

void StatusBannerOverlay::ReleaseBackbuffer() {
    if (mem_dc_) {
        if (old_bmp_) {
            ::SelectObject(mem_dc_, old_bmp_);
            old_bmp_ = nullptr;
        }
        if (dib_) {
            ::DeleteObject(dib_);
            dib_ = nullptr;
        }
        ::DeleteDC(mem_dc_);
        mem_dc_ = nullptr;
    }
    dib_bits_ = nullptr;
    width_ = 0;
    height_ = 0;
}

bool StatusBannerOverlay::EnsureTextFormats(float scale) {
    if (!dwrite_factory_) return false;
    if (fmt_title_ && fmt_badge_ && fmt_detail_ && fmt_hint_ && std::fabs(text_scale_ - scale) < 0.02f) {
        return true;
    }

    fmt_title_.Reset();
    fmt_badge_.Reset();
    fmt_detail_.Reset();
    fmt_hint_.Reset();

    auto make_fmt = [&](float base_px, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align,
                        Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dwrite_factory_->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr, weight,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                std::max(11.0f, base_px * scale), L"zh-CN", &out))) {
            return false;
        }
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TRIMMING trim{};
        trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
        Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(dwrite_factory_->CreateEllipsisTrimmingSign(out.Get(), &ellipsis))) {
            out->SetTrimming(&trim, ellipsis.Get());
        }
        return true;
    };

    if (!make_fmt(17.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, fmt_title_) ||
        !make_fmt(15.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, fmt_badge_) ||
        !make_fmt(13.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, fmt_detail_) ||
        !make_fmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING, fmt_hint_)) {
        return false;
    }

    text_scale_ = scale;
    return true;
}

bool StatusBannerOverlay::PaintToBackbuffer(const StatusBannerState& state, float scale) {
    if (!d2d_factory_ || !mem_dc_ || !dib_bits_ || width_ <= 0 || height_ <= 0) return false;
    if (!EnsureTextFormats(scale)) return false;

    const RECT bind_rc{0, 0, width_, height_};
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!rt_ && !CreateRenderTarget()) return false;

        std::memset(dib_bits_, 0, static_cast<size_t>(width_) * static_cast<size_t>(height_) * 4u);

        const HRESULT bind_hr = rt_->BindDC(mem_dc_, &bind_rc);
        if (bind_hr == D2DERR_RECREATE_TARGET) {
            if (!CreateRenderTarget()) return false;
            continue;
        }
        if (FAILED(bind_hr)) return false;

        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_bg;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_accent;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_border;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_badge_bg;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_text;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_muted;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_track;

        if (FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(10.0f / 255.0f, 14.0f / 255.0f, 22.0f / 255.0f, 0.90f), &br_bg)) ||
            FAILED(rt_->CreateSolidColorBrush(AccentColorFor(state.tone, 1.0f), &br_accent)) ||
            FAILED(rt_->CreateSolidColorBrush(AccentColorFor(state.tone, 0.65f), &br_border)) ||
            FAILED(rt_->CreateSolidColorBrush(AccentColorFor(state.tone, 0.16f), &br_badge_bg)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.98f), &br_text)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(0.68f, 0.74f, 0.84f, 0.95f), &br_muted)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), &br_track))) {
            if (attempt == 0 && CreateRenderTarget()) continue;
            return false;
        }

        const float fw = static_cast<float>(width_);
        const float fh = static_cast<float>(height_);
        const float pad = 3.0f * scale;
        const float radius = 8.0f * scale;
        const float accent_w = 5.0f * scale;

        rt_->BeginDraw();
        rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        rt_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        // Card background + tactical border
        const D2D1_ROUNDED_RECT card = D2D1::RoundedRect(
            D2D1::RectF(pad, pad, fw - pad, fh - pad), radius, radius);
        rt_->FillRoundedRectangle(card, br_bg.Get());
        rt_->DrawRoundedRectangle(card, br_border.Get(), std::max(1.25f, 1.5f * scale));

        // Left vertical tactical accent stripe
        const D2D1_ROUNDED_RECT stripe = D2D1::RoundedRect(
            D2D1::RectF(pad + 6.0f * scale, pad + 10.0f * scale,
                        pad + 6.0f * scale + accent_w, fh - pad - 14.0f * scale),
            accent_w * 0.5f, accent_w * 0.5f);
        rt_->FillRoundedRectangle(stripe, br_accent.Get());

        const float content_l = pad + 18.0f * scale + accent_w;
        const float content_r = fw - pad - 16.0f * scale;

        // Optional step badge ("2 / 4") in top-right corner
        float title_r = content_r;
        if (state.step_total > 0) {
            const float badge_w = 64.0f * scale;
            const float badge_h = 26.0f * scale;
            const D2D1_RECT_F badge_rc = D2D1::RectF(
                content_r - badge_w, pad + 10.0f * scale,
                content_r, pad + 10.0f * scale + badge_h);
            const D2D1_ROUNDED_RECT badge_rr = D2D1::RoundedRect(badge_rc, 5.0f * scale, 5.0f * scale);
            rt_->FillRoundedRectangle(badge_rr, br_badge_bg.Get());
            rt_->DrawRoundedRectangle(badge_rr, br_border.Get(), 1.0f);

            const std::wstring badge_txt = std::to_wstring(std::clamp(state.step_done, 0, state.step_total)) +
                                           L" / " + std::to_wstring(state.step_total);
            rt_->DrawTextW(badge_txt.c_str(), static_cast<UINT32>(badge_txt.size()),
                           fmt_badge_.Get(), badge_rc, br_accent.Get());
            title_r = badge_rc.left - 10.0f * scale;
        }

        // Top headline (bold warning / result)
        const D2D1_RECT_F title_rc = D2D1::RectF(
            content_l, pad + 8.0f * scale, title_r, pad + 38.0f * scale);
        rt_->DrawTextW(state.title.c_str(), static_cast<UINT32>(state.title.size()),
                       fmt_title_.Get(), title_rc, br_accent.Get());

        // Bottom detail line + right-aligned cancel hint
        const float detail_top = pad + 40.0f * scale;
        const float detail_bot = fh - pad - 14.0f * scale;
        float detail_r = content_r;
        if (!state.cancel_hint.empty()) {
            const float hint_w = std::min((content_r - content_l) * 0.44f, 215.0f * scale);
            const D2D1_RECT_F hint_rc = D2D1::RectF(content_r - hint_w, detail_top, content_r, detail_bot);
            rt_->DrawTextW(state.cancel_hint.c_str(), static_cast<UINT32>(state.cancel_hint.size()),
                           fmt_hint_.Get(), hint_rc, br_muted.Get());
            detail_r = hint_rc.left - 10.0f * scale;
        }
        if (!state.detail.empty() && detail_r > content_l + 20.0f) {
            const D2D1_RECT_F detail_rc = D2D1::RectF(content_l, detail_top, detail_r, detail_bot);
            rt_->DrawTextW(state.detail.c_str(), static_cast<UINT32>(state.detail.size()),
                           fmt_detail_.Get(), detail_rc, br_text.Get());
        }

        // Bottom thin progress track + fill bar
        const float bar_h = std::max(3.0f, 3.5f * scale);
        const float bar_y = fh - pad - 7.0f * scale;
        const D2D1_ROUNDED_RECT track_rr = D2D1::RoundedRect(
            D2D1::RectF(content_l, bar_y, content_r, bar_y + bar_h), bar_h * 0.5f, bar_h * 0.5f);
        rt_->FillRoundedRectangle(track_rr, br_track.Get());

        float frac = 0.0f;
        if (state.tone == StatusBannerTone::Success) {
            frac = 1.0f;
        } else if (state.step_total > 0) {
            // Keep a minimal active sliver (12%) at 0/N so the player immediately sees activity.
            frac = std::clamp(static_cast<float>(state.step_done) / static_cast<float>(state.step_total),
                              (state.tone == StatusBannerTone::Active) ? 0.12f : 0.0f, 1.0f);
        }
        if (frac > 0.001f) {
            const float fill_r = content_l + (content_r - content_l) * frac;
            const D2D1_ROUNDED_RECT fill_rr = D2D1::RoundedRect(
                D2D1::RectF(content_l, bar_y, std::max(content_l + bar_h, fill_r), bar_y + bar_h),
                bar_h * 0.5f, bar_h * 0.5f);
            rt_->FillRoundedRectangle(fill_rr, br_accent.Get());
        }

        const HRESULT end_hr = rt_->EndDraw();
        if (SUCCEEDED(end_hr)) {
            return true;
        }
        if (end_hr == D2DERR_RECREATE_TARGET) {
            if (!CreateRenderTarget()) return false;
            continue;
        }
        return false;
    }
    return false;
}

bool StatusBannerOverlay::Show(HWND ref_wnd, const StatusBannerState& state) {
    if (!hwnd_) return false;

    const RECT target = ResolveTargetRect(ref_wnd);
    const int target_w = std::max(320, static_cast<int>(target.right - target.left));
    const int target_h = std::max(240, static_cast<int>(target.bottom - target.top));

    // Scale crisply across 720p..4K while capping size so it sits cleanly in the empty top-center strip.
    const float scale = std::clamp(static_cast<float>(target_h) / 1080.0f, 0.85f, 1.60f);
    const int w = std::min(target_w - 40, static_cast<int>(std::lround(560.0f * scale)));
    const int h = static_cast<int>(std::lround(84.0f * scale));
    if (!EnsureBackbuffer(w, h)) return false;
    if (!PaintToBackbuffer(state, scale)) return false;

    const int x = target.left + (target_w - w) / 2;
    const int y = target.top + std::max(14, static_cast<int>(std::lround(static_cast<float>(target_h) * 0.022f)));

    POINT pt_dst{x, y};
    POINT pt_src{0, 0};
    SIZE sz{w, h};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;

    const bool pos_changed = !visible_ || (win_x_ != x) || (win_y_ != y);
    HDC screen_dc = ::GetDC(nullptr);
    const BOOL ok = ::UpdateLayeredWindow(hwnd_, screen_dc,
                                          pos_changed ? &pt_dst : nullptr,
                                          &sz, mem_dc_, &pt_src, 0, &bf, ULW_ALPHA);
    ::ReleaseDC(nullptr, screen_dc);
    if (!ok) return false;

    win_x_ = x;
    win_y_ = y;
    if (!visible_) {
        // Show once without stealing focus or churning Z-order on subsequent progress updates.
        ::SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_SHOWWINDOW);
        visible_ = true;
    }
    return true;
}

void StatusBannerOverlay::Hide() {
    if (hwnd_ && visible_) {
        ::ShowWindow(hwnd_, SW_HIDE);
    }
    visible_ = false;
}

}  // namespace hd2
