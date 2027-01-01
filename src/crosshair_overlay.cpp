#include "crosshair_overlay.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hd2 {

namespace {

constexpr wchar_t kCrosshairClassName[] = L"HD2StratagemCrosshairOverlayWnd";

int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return 0;
}

}  // namespace

CrosshairOverlay::~CrosshairOverlay() {
    Shutdown();
}

LRESULT CALLBACK CrosshairOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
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

bool CrosshairOverlay::VisualsEqual(const CrosshairConfig& a, const CrosshairConfig& b) {
    // Opacity is applied via UpdateLayeredWindow SourceConstantAlpha (zero DIB repaint needed).
    return a.style == b.style &&
           a.color_hex == b.color_hex &&
           std::fabs(a.size_px - b.size_px) < 0.05f &&
           std::fabs(a.thickness_px - b.thickness_px) < 0.05f &&
           std::fabs(a.gap_px - b.gap_px) < 0.05f &&
           std::fabs(a.dot_radius_px - b.dot_radius_px) < 0.05f &&
           a.outline == b.outline;
}

D2D1_COLOR_F CrosshairOverlay::ParseHexColor(std::string_view hex, float alpha) {
    if (hex.size() == 7 && hex[0] == '#') {
        const float r = static_cast<float>((HexVal(hex[1]) << 4) | HexVal(hex[2])) / 255.0f;
        const float g = static_cast<float>((HexVal(hex[3]) << 4) | HexVal(hex[4])) / 255.0f;
        const float b = static_cast<float>((HexVal(hex[5]) << 4) | HexVal(hex[6])) / 255.0f;
        return D2D1::ColorF(r, g, b, alpha);
    }
    return D2D1::ColorF(0.22f, 0.95f, 1.0f, alpha);
}

bool CrosshairOverlay::Initialize(HINSTANCE hinst, std::string& err_out) {
    hinst_ = hinst;

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_factory_.GetAddressOf()))) {
        err_out = "Crosshair D2D1CreateFactory failed";
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &CrosshairOverlay::WndProc;
    wc.hInstance = hinst_;
    wc.lpszClassName = kCrosshairClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        err_out = "RegisterClassExW for crosshair failed";
        return false;
    }
    class_registered_ = true;

    const DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
                     WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    hwnd_ = CreateWindowExW(ex, kCrosshairClassName, L"HD2 Tactical Crosshair", WS_POPUP,
                            0, 0, kSize, kSize, nullptr, nullptr, hinst_, nullptr);
    if (!hwnd_) {
        err_out = "CreateWindowExW for crosshair failed";
        return false;
    }

    if (!CreateRenderTargetAndBrushes()) {
        err_out = "Crosshair CreateDCRenderTarget / CreateSolidColorBrush failed";
        Shutdown();
        return false;
    }

    if (!EnsureBackbuffer()) {
        err_out = "Crosshair EnsureBackbuffer failed";
        Shutdown();
        return false;
    }

    CenterOn(nullptr, 0, 0);
    return true;
}

bool CrosshairOverlay::CreateRenderTargetAndBrushes() {
    if (!d2d_factory_) return false;
    br_fg_.Reset();
    br_outline_.Reset();
    rt_.Reset();

    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(d2d_factory_->CreateDCRenderTarget(&props, &rt_))) {
        return false;
    }
    if (FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(0.22f, 0.95f, 1.0f, 1.0f), &br_fg_)) ||
        FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.92f), &br_outline_))) {
        br_fg_.Reset();
        br_outline_.Reset();
        rt_.Reset();
        return false;
    }
    return true;
}

bool CrosshairOverlay::EnsureBackbuffer() {
    if (mem_dc_ && dib_ && dib_bits_) return true;
    ReleaseBackbuffer();

    HDC screen_dc = GetDC(nullptr);
    mem_dc_ = CreateCompatibleDC(screen_dc);
    ReleaseDC(nullptr, screen_dc);
    if (!mem_dc_) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kSize;
    bmi.bmiHeader.biHeight = -kSize;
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

void CrosshairOverlay::ReleaseBackbuffer() {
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

void CrosshairOverlay::CenterOn(HWND ref_wnd, int offset_x, int offset_y) {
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

    const int cx = (target_rc.left + target_rc.right) / 2 + std::clamp(offset_x, -15, 15);
    const int cy = (target_rc.top + target_rc.bottom) / 2 + std::clamp(offset_y, -15, 15);
    const int next_x = cx - kSize / 2;
    const int next_y = cy - kSize / 2;

    if (win_x_ == next_x && win_y_ == next_y) return;
    win_x_ = next_x;
    win_y_ = next_y;
    geometry_dirty_ = true;
}

bool CrosshairOverlay::PaintToBackbuffer(const CrosshairConfig& cfg) {
    if (!mem_dc_) return false;
    if ((!rt_ || !br_fg_ || !br_outline_) && !CreateRenderTargetAndBrushes()) return false;

    const float sz = std::clamp(cfg.size_px, 4.0f, 36.0f);
    const float thick = std::clamp(cfg.thickness_px, 1.0f, 5.0f);
    const float gap = std::clamp(cfg.gap_px, 0.0f, 14.0f);
    const float dot_r = std::clamp(cfg.dot_radius_px, 1.0f, 6.0f);

    const float cx = static_cast<float>(kSize) * 0.5f;
    const float cy = static_cast<float>(kSize) * 0.5f;
    // Snap horizontal/vertical lines to pixel centers (+0.5px) for odd integer stroke widths (1px, 3px, 5px).
    const bool odd_stroke = (static_cast<int>(std::lround(thick)) & 1) != 0;
    const float line_cx = odd_stroke ? (cx + 0.5f) : cx;
    const float line_cy = odd_stroke ? (cy + 0.5f) : cy;

    RECT bind_rc{0, 0, kSize, kSize};
    for (int attempt = 0; attempt < 2; ++attempt) {
        if ((!rt_ || !br_fg_ || !br_outline_) && !CreateRenderTargetAndBrushes()) return false;
        const HRESULT bind_hr = rt_->BindDC(mem_dc_, &bind_rc);
        if (FAILED(bind_hr)) {
            if (bind_hr == D2DERR_RECREATE_TARGET && CreateRenderTargetAndBrushes()) continue;
            return false;
        }

        // Paint foreground at full 1.0f alpha (outline at 0.92f) so overlapping arms at gap=0
        // never create a double-blended hotspot; user opacity is applied uniformly via SourceConstantAlpha.
        br_fg_->SetColor(ParseHexColor(cfg.color_hex, 1.0f));
        br_outline_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.92f));

        rt_->BeginDraw();
        rt_->SetTransform(D2D1::Matrix3x2F::Identity());
        rt_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        auto draw_pass = [&](ID2D1Brush* br, float stroke_pad, float radius_pad) {
            const float sw = thick + stroke_pad;
            const float dr = dot_r + radius_pad;
            const float arm_in = std::max(0.0f, gap - stroke_pad * 0.35f);
            const float arm_out = gap + sz + stroke_pad * 0.35f;

            switch (cfg.style) {
                case CrosshairStyle::Dot:
                    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), dr, dr), br);
                    break;

                case CrosshairStyle::Cross:
                    if (arm_in <= 0.01f) {
                        rt_->DrawLine(D2D1::Point2F(line_cx - arm_out, line_cy),
                                      D2D1::Point2F(line_cx + arm_out, line_cy), br, sw);
                        rt_->DrawLine(D2D1::Point2F(line_cx, line_cy - arm_out),
                                      D2D1::Point2F(line_cx, line_cy + arm_out), br, sw);
                    } else {
                        rt_->DrawLine(D2D1::Point2F(line_cx - arm_out, line_cy),
                                      D2D1::Point2F(line_cx - arm_in, line_cy), br, sw);
                        rt_->DrawLine(D2D1::Point2F(line_cx + arm_in, line_cy),
                                      D2D1::Point2F(line_cx + arm_out, line_cy), br, sw);
                        rt_->DrawLine(D2D1::Point2F(line_cx, line_cy - arm_out),
                                      D2D1::Point2F(line_cx, line_cy - arm_in), br, sw);
                        rt_->DrawLine(D2D1::Point2F(line_cx, line_cy + arm_in),
                                      D2D1::Point2F(line_cx, line_cy + arm_out), br, sw);
                    }
                    break;

                case CrosshairStyle::CircleDot: {
                    const float ring_r = std::max(5.0f, sz);
                    rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), ring_r, ring_r), br, sw);
                    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), dr, dr), br);
                    break;
                }

                case CrosshairStyle::TPost:
                    // Open top sightline for clear headshots/weakpoint tracking + crisp center dot
                    rt_->DrawLine(D2D1::Point2F(line_cx - arm_out, line_cy),
                                  D2D1::Point2F(line_cx - arm_in, line_cy), br, sw);
                    rt_->DrawLine(D2D1::Point2F(line_cx + arm_in, line_cy),
                                  D2D1::Point2F(line_cx + arm_out, line_cy), br, sw);
                    rt_->DrawLine(D2D1::Point2F(line_cx, line_cy + arm_in),
                                  D2D1::Point2F(line_cx, line_cy + arm_out), br, sw);
                    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(line_cx, line_cy), dr, dr), br);
                    break;
            }
        };

        if (cfg.outline) {
            draw_pass(br_outline_.Get(), 2.0f, 1.2f);
        }
        draw_pass(br_fg_.Get(), 0.0f, 0.0f);

        const HRESULT end_hr = rt_->EndDraw();
        if (SUCCEEDED(end_hr)) {
            painted_cfg_ = cfg;
            surface_painted_ = true;
            return true;
        }
        if (end_hr == D2DERR_RECREATE_TARGET) {
            if (!CreateRenderTargetAndBrushes()) return false;
            continue;
        }
        return false;
    }
    return false;
}

bool CrosshairOverlay::CommitSurface(bool ensure_shown, BYTE const_alpha) {
    if (!hwnd_ || !mem_dc_) return false;

    const bool was_shown = hwnd_shown_;
    const bool waking_visible = (const_alpha > 0) && !alpha_visible_;

    POINT pt_dst{win_x_, win_y_};
    SIZE sz{kSize, kSize};
    POINT pt_src{0, 0};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = const_alpha;
    bf.AlphaFormat = AC_SRC_ALPHA;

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

    if (ensure_shown && !was_shown) {
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_SHOWWINDOW);
        hwnd_shown_ = true;
    } else if (ensure_shown && was_shown && waking_visible) {
        // Re-assert TOPMOST when waking from transparent standby so other overlays cannot bury the reticle.
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
    }
    alpha_visible_ = (const_alpha > 0);
    last_const_alpha_ = const_alpha;
    return true;
}

bool CrosshairOverlay::ArmStandby(HWND ref_wnd, const CrosshairConfig& cfg) {
    if (!hwnd_ || !mem_dc_) return false;
    CenterOn(ref_wnd, cfg.offset_x, cfg.offset_y);
    if (!surface_painted_ || !VisualsEqual(painted_cfg_, cfg)) {
        if (!PaintToBackbuffer(cfg)) return false;
        return CommitSurface(true, 0);
    }
    if (!hwnd_shown_ || geometry_dirty_) {
        return CommitSurface(true, 0);
    }
    if (alpha_visible_) {
        return ClearToTransparent();
    }
    return true;
}

bool CrosshairOverlay::ShowCrosshair(HWND ref_wnd, const CrosshairConfig& cfg) {
    if (!hwnd_ || !mem_dc_) return false;
    CenterOn(ref_wnd, cfg.offset_x, cfg.offset_y);

    const bool need_paint = !surface_painted_ || !VisualsEqual(painted_cfg_, cfg);
    if (need_paint) {
        if (!PaintToBackbuffer(cfg)) return false;
    }

    const float alpha = std::clamp(cfg.opacity, 0.25f, 1.0f);
    const BYTE target_alpha = static_cast<BYTE>(std::clamp<long>(std::lround(alpha * 255.0f), 1L, 255L));

    if (hwnd_shown_ && alpha_visible_ && !need_paint && !geometry_dirty_ && last_const_alpha_ == target_alpha) {
        return true;
    }

    // Commit the 128x128 surface with mem_dc_ + SourceConstantAlpha=round(opacity*255)
    // so Win11 4K HDR DirectFlip/MPO reliably composites the crosshair on wake from alpha=0 standby.
    return CommitSurface(true, target_alpha);
}

bool CrosshairOverlay::ClearToTransparent() {
    if (!hwnd_ || !hwnd_shown_) {
        alpha_visible_ = false;
        last_const_alpha_ = 0;
        return true;
    }
    if (!alpha_visible_ && !geometry_dirty_) return true;

    if (!geometry_dirty_) {
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 0;
        bf.AlphaFormat = AC_SRC_ALPHA;
        if (UpdateLayeredWindow(hwnd_, nullptr, nullptr, nullptr, nullptr, nullptr, 0, &bf, ULW_ALPHA)) {
            last_ulw_error_ = 0;
            alpha_visible_ = false;
            last_const_alpha_ = 0;
            return true;
        }
        last_ulw_error_ = GetLastError();
    }

    return CommitSurface(false, 0);
}

void CrosshairOverlay::Hide() {
    if (hwnd_ && hwnd_shown_) {
        ShowWindow(hwnd_, SW_HIDE);
        hwnd_shown_ = false;
    }
    alpha_visible_ = false;
    last_const_alpha_ = 0;
}

void CrosshairOverlay::Shutdown() {
    Hide();
    ReleaseBackbuffer();
    br_fg_.Reset();
    br_outline_.Reset();
    rt_.Reset();
    d2d_factory_.Reset();
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (class_registered_ && hinst_) {
        UnregisterClassW(kCrosshairClassName, hinst_);
        class_registered_ = false;
    }
}

}  // namespace hd2
