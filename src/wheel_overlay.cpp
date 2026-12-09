#include "wheel_overlay.hpp"

#include "debug_log.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace hd2 {

namespace {

constexpr wchar_t kWheelClassName[] = L"HD2StratagemWheelOverlayWnd";

std::wstring TruncateWide(const std::wstring& s, size_t max_chars) {
    if (max_chars == 0 || s.size() <= max_chars) return s;
    return s.substr(0, max_chars - 1) + L"…";
}

uint64_t QuickImageHash(const BgraImage& img) {
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    mix(static_cast<uint64_t>(img.width));
    mix(static_cast<uint64_t>(img.height));
    const size_t n = img.bgra.size();
    const size_t step = std::max<size_t>(1, n / 64);
    for (size_t i = 0; i < n; i += step) {
        mix(img.bgra[i]);
    }
    return h;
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
    Shutdown();
    hinst_ = hinst;

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_factory_.GetAddressOf()))) {
        err_out = "D2D1CreateFactory failed";
        Shutdown();
        return false;
    }
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dwrite_factory_.GetAddressOf())))) {
        err_out = "DWriteCreateFactory failed";
        Shutdown();
        return false;
    }

    auto make_fmt = [&](float size, DWRITE_FONT_WEIGHT weight,
                        Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dwrite_factory_->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
            return false;
        }
        out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        return true;
    };

    if (!make_fmt(15.5f, DWRITE_FONT_WEIGHT_BOLD, font_center_title_) ||
        !make_fmt(16.0f, DWRITE_FONT_WEIGHT_BOLD, font_center_code_) ||
        !make_fmt(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, font_sector_) ||
        !make_fmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, font_badge_)) {
        err_out = "CreateTextFormat failed";
        Shutdown();
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &WheelOverlay::WndProc;
    wc.hInstance = hinst_;
    wc.lpszClassName = kWheelClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        err_out = "RegisterClassExW failed";
        Shutdown();
        return false;
    }
    class_registered_ = true;

    const DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
                     WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    hwnd_ = CreateWindowExW(ex, kWheelClassName, L"HD2 Stratagem Wheel", WS_POPUP,
                            0, 0, win_w_, win_h_, nullptr, nullptr, hinst_, nullptr);
    if (!hwnd_) {
        err_out = "CreateWindowExW failed";
        Shutdown();
        return false;
    }

    // Prevent the wheel from ever appearing inside HUD screen captures.
    SetWindowDisplayAffinity(hwnd_, WDA_EXCLUDEFROMCAPTURE);

    if (!CreateRenderTargetResources()) {
        err_out = "CreateDCRenderTarget/brushes failed";
        Shutdown();
        return false;
    }

    CenterOnMonitorOf(nullptr, 1.0f);
    if (!EnsureBackbuffer(win_w_, win_h_)) {
        err_out = "EnsureBackbuffer failed";
        Shutdown();
        return false;
    }
    return true;
}

bool WheelOverlay::CreateRenderTargetResources() {
    DiscardRenderTargetResources();
    if (!d2d_factory_) return false;

    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(d2d_factory_->CreateDCRenderTarget(&props, &rt_)) || !rt_) {
        return false;
    }

    const D2D1_COLOR_F white = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
    auto mk = [&](Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>& br) -> bool {
        return SUCCEEDED(rt_->CreateSolidColorBrush(white, &br)) && br != nullptr;
    };
    if (!mk(br_disc_) || !mk(br_center_) || !mk(br_line_) || !mk(br_gold_) ||
        !mk(br_text_) || !mk(br_sub_) || !mk(br_pill_) || !mk(br_hi_) ||
        !mk(br_hi_edge_) || !mk(br_cat_) || !mk(br_fill_)) {
        DiscardRenderTargetResources();
        return false;
    }
    return true;
}

void WheelOverlay::DiscardRenderTargetResources() {
    icon_bitmaps_.clear();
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
    rt_.Reset();
}

ID2D1Bitmap* WheelOverlay::GetOrUploadIconBitmap(const std::string& key, const BgraImage& img) {
    if (!rt_ || img.Empty()) return nullptr;
    const uint64_t h = QuickImageHash(img);
    auto it = icon_bitmaps_.find(key);
    if (it != icon_bitmaps_.end() &&
        it->second.bitmap &&
        it->second.width == img.width &&
        it->second.height == img.height &&
        it->second.hash == h) {
        return it->second.bitmap.Get();
    }

    if (icon_bitmaps_.size() >= 128) {
        icon_bitmaps_.clear();
    }

    Microsoft::WRL::ComPtr<ID2D1Bitmap> bmp;
    const D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    if (FAILED(rt_->CreateBitmap(
            D2D1::SizeU(static_cast<UINT32>(img.width), static_cast<UINT32>(img.height)),
            img.bgra.data(), static_cast<UINT32>(img.width * 4), bp, &bmp)) || !bmp) {
        return nullptr;
    }

    CachedIconBitmap entry{};
    entry.width = img.width;
    entry.height = img.height;
    entry.hash = h;
    entry.bitmap = bmp;
    icon_bitmaps_[key] = std::move(entry);
    return bmp.Get();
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
    HMONITOR mon = ref_wnd
                       ? MonitorFromWindow(ref_wnd, MONITOR_DEFAULTTONEAREST)
                       : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return;

    const int mon_w = mi.rcMonitor.right - mi.rcMonitor.left;
    const int mon_h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    const float clamped_scale = std::clamp(user_scale, 0.65f, 1.60f);
    const int side = std::clamp(
        static_cast<int>(std::min(mon_w, mon_h) * 0.48f * clamped_scale), 420, 1280);
    EnsureBackbuffer(side, side);

    win_x_ = mi.rcMonitor.left + (mon_w - win_w_) / 2;
    win_y_ = mi.rcMonitor.top + (mon_h - win_h_) / 2;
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

void WheelOverlay::Hide() {
    if (hwnd_ && visible_) {
        ShowWindow(hwnd_, SW_HIDE);
        visible_ = false;
    }
}

HRESULT WheelOverlay::DrawFrame(const WheelRenderState& state) {
    if (!rt_ || !mem_dc_ || !br_disc_ || !br_center_ || !br_line_ || !br_gold_ ||
        !br_text_ || !br_sub_ || !br_pill_ || !br_hi_ || !br_hi_edge_ || !br_cat_ || !br_fill_) {
        return D2DERR_RECREATE_TARGET;
    }

    RECT bind_rc{0, 0, win_w_, win_h_};
    HRESULT hr = rt_->BindDC(mem_dc_, &bind_rc);
    if (FAILED(hr)) return hr;

    constexpr float kVirt = 640.0f;
    const float ui_scale = static_cast<float>(win_w_) / kVirt;
    const float alpha = std::clamp(state.opacity, 0.35f, 1.0f);

    rt_->BeginDraw();
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    rt_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    rt_->SetTransform(D2D1::Matrix3x2F::Scale(ui_scale, ui_scale));

    const float cx = kVirt * 0.5f;
    const float cy = kVirt * 0.51f;
    const float outer_r = 252.0f;
    const float inner_r = 92.0f;

    br_disc_->SetColor(D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.80f * alpha));
    br_center_->SetColor(D2D1::ColorF(0.04f, 0.05f, 0.08f, 0.92f * alpha));
    br_line_->SetColor(D2D1::ColorF(0.75f, 0.80f, 0.88f, 0.32f * alpha));
    br_gold_->SetColor(D2D1::ColorF(1.00f, 0.84f, 0.16f, 0.98f * alpha));
    br_text_->SetColor(D2D1::ColorF(0.96f, 0.98f, 1.00f, 0.98f * alpha));
    br_sub_->SetColor(D2D1::ColorF(0.72f, 0.78f, 0.85f, 0.90f * alpha));
    br_pill_->SetColor(D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.86f * alpha));

    // Main outer tactical disc
    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), outer_r, outer_r), br_disc_.Get());

    const int n = static_cast<int>(state.items.size());
    const int active = (state.math.sector >= 0 && state.math.sector < n) ? state.math.sector : -1;

    if (n > 0) {
        const double span = (2.0 * kPi) / static_cast<double>(n);

        // Highlight active sector wedge
        if (active >= 0) {
            br_hi_->SetColor(CategoryAccent(state.items[active].color, 0.34f * alpha));
            br_hi_edge_->SetColor(CategoryAccent(state.items[active].color, 0.96f * alpha));

            if (n == 1) {
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), outer_r, outer_r), br_hi_.Get());
                rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), outer_r, outer_r), br_hi_edge_.Get(), 3.0f);
            } else {
                const double mid = active * span - kPi * 0.5;
                const double a0 = mid - span * 0.5;
                const double a1 = mid + span * 0.5;
                const D2D1_ARC_SIZE arc_sz = (span > kPi) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;

                Microsoft::WRL::ComPtr<ID2D1PathGeometry> wedge;
                if (SUCCEEDED(d2d_factory_->CreatePathGeometry(&wedge))) {
                    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(wedge->Open(&sink))) {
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
                        sink->Close();
                        rt_->FillGeometry(wedge.Get(), br_hi_.Get());
                        rt_->DrawGeometry(wedge.Get(), br_hi_edge_.Get(), 2.8f);
                    }
                }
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
        const float icon_sz = (n <= 6) ? 62.0f : ((n <= 8) ? 54.0f : 46.0f);

        for (int i = 0; i < n; ++i) {
            const auto& item = state.items[i];
            const double mid = (n == 1) ? (-kPi * 0.5) : (i * span - kPi * 0.5);
            const float ix = cx + item_r * static_cast<float>(std::cos(mid));
            const float iy = cy + item_r * static_cast<float>(std::sin(mid));
            const float box_y = iy - 10.0f;
            const D2D1_RECT_F icon_rc = D2D1::RectF(
                ix - icon_sz * 0.5f, box_y - icon_sz * 0.5f,
                ix + icon_sz * 0.5f, box_y + icon_sz * 0.5f);

            br_cat_->SetColor(CategoryAccent(item.color, (i == active ? 1.0f : 0.78f) * alpha));

            if (!item.icon.Empty()) {
                const std::string cache_key =
                    !item.stratagem_id.empty() ? item.stratagem_id : ("slot_" + std::to_string(i));
                if (ID2D1Bitmap* bmp = GetOrUploadIconBitmap(cache_key, item.icon)) {
                    rt_->DrawBitmap(bmp, icon_rc, (i == active) ? 1.0f : (0.90f * alpha));
                }
                rt_->DrawRectangle(icon_rc, br_cat_.Get(), (i == active) ? 2.6f : 1.4f);
            } else {
                // Tactical fallback badge when icon isn't cached yet
                br_fill_->SetColor(CategoryAccent(item.color, 0.22f * alpha));
                const auto rrc = D2D1::RoundedRect(icon_rc, 6.0f, 6.0f);
                rt_->FillRoundedRectangle(rrc, br_fill_.Get());
                rt_->DrawRoundedRectangle(rrc, br_cat_.Get(), (i == active) ? 2.6f : 1.6f);
                wchar_t num_buf[16];
                std::swprintf(num_buf, _countof(num_buf), L"#%d", i + 1);
                rt_->DrawTextW(num_buf, static_cast<UINT32>(wcslen(num_buf)), font_center_title_.Get(),
                               icon_rc, br_text_.Get());
            }

            const std::wstring short_name = TruncateWide(Utf8ToWide(item.display_name), (n <= 8) ? 8 : 6);
            const D2D1_RECT_F lbl_rc = D2D1::RectF(ix - 54.0f, box_y + icon_sz * 0.5f + 2.0f,
                                                   ix + 54.0f, box_y + icon_sz * 0.5f + 24.0f);
            rt_->DrawTextW(short_name.c_str(), static_cast<UINT32>(short_name.size()),
                           font_sector_.Get(), lbl_rc, (i == active) ? br_gold_.Get() : br_text_.Get());
        }
    }

    // Outer & center rings
    rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), outer_r, outer_r), br_line_.Get(), 2.0f);
    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), inner_r, inner_r), br_center_.Get());
    rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), inner_r, inner_r),
                     (active >= 0) ? br_gold_.Get() : br_line_.Get(), 2.2f);

    // Center content: selected stratagem name + arrows OR deadzone/scanning state
    if (n == 0) {
        const wchar_t* msg = L"正在识别\n战备栏...";
        rt_->DrawTextW(msg, static_cast<UINT32>(wcslen(msg)), font_center_title_.Get(),
                       D2D1::RectF(cx - 80.0f, cy - 35.0f, cx + 80.0f, cy + 35.0f), br_sub_.Get());
    } else if (active < 0) {
        const wchar_t* msg = L"滑动选择战备\n松手取消";
        rt_->DrawTextW(msg, static_cast<UINT32>(wcslen(msg)), font_sector_.Get(),
                       D2D1::RectF(cx - 80.0f, cy - 30.0f, cx + 80.0f, cy + 30.0f), br_sub_.Get());
    } else {
        const auto& sel = state.items[active];
        const std::wstring name_w = TruncateWide(Utf8ToWide(sel.display_name), 11);
        const std::wstring arrows_w = Utf8ToWide(CodeToArrowsUtf8(sel.code));
        const wchar_t* tag = sel.unknown_new ? L"实时新战备" : (sel.fuzzy_repaired ? L"库纠偏校验" : L"双向校验");

        rt_->DrawTextW(name_w.c_str(), static_cast<UINT32>(name_w.size()), font_center_title_.Get(),
                       D2D1::RectF(cx - 82.0f, cy - 52.0f, cx + 82.0f, cy - 10.0f), br_text_.Get());
        rt_->DrawTextW(arrows_w.c_str(), static_cast<UINT32>(arrows_w.size()), font_center_code_.Get(),
                       D2D1::RectF(cx - 84.0f, cy - 10.0f, cx + 84.0f, cy + 26.0f), br_gold_.Get());
        rt_->DrawTextW(tag, static_cast<UINT32>(wcslen(tag)), font_badge_.Get(),
                       D2D1::RectF(cx - 75.0f, cy + 26.0f, cx + 75.0f, cy + 52.0f), br_sub_.Get());
    }

    // Radial directional pointer dot along inner ring
    const float max_r = std::max(40.0f, state.max_radius_px);
    const float norm_r = std::clamp(state.math.radius / max_r, 0.0f, 1.0f);
    if (norm_r > 0.04f) {
        const float px = cx + (state.math.vec_x / max_r) * (inner_r * 0.95f);
        const float py = cy + (state.math.vec_y / max_r) * (inner_r * 0.95f);
        rt_->DrawLine(D2D1::Point2F(cx, cy), D2D1::Point2F(px, py), br_gold_.Get(), 2.4f);
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), 5.5f, 5.5f), br_gold_.Get());
    }

    // Top compact mode badge
    if (!state.mode_badge.empty()) {
        const auto pill = D2D1::RoundedRect(D2D1::RectF(cx - 160.0f, 10.0f, cx + 160.0f, 38.0f), 12.0f, 12.0f);
        rt_->FillRoundedRectangle(pill, br_pill_.Get());
        rt_->DrawRoundedRectangle(pill, br_line_.Get(), 1.0f);
        rt_->DrawTextW(state.mode_badge.c_str(), static_cast<UINT32>(state.mode_badge.size()),
                       font_badge_.Get(), D2D1::RectF(cx - 155.0f, 10.0f, cx + 155.0f, 38.0f), br_sub_.Get());
    }

    // Bottom hint pill
    if (!state.hint_text.empty()) {
        const auto pill = D2D1::RoundedRect(D2D1::RectF(cx - 180.0f, kVirt - 38.0f, cx + 180.0f, kVirt - 10.0f), 12.0f, 12.0f);
        rt_->FillRoundedRectangle(pill, br_pill_.Get());
        rt_->DrawRoundedRectangle(pill, br_line_.Get(), 1.0f);
        rt_->DrawTextW(state.hint_text.c_str(), static_cast<UINT32>(state.hint_text.size()),
                       font_badge_.Get(), D2D1::RectF(cx - 175.0f, kVirt - 38.0f, cx + 175.0f, kVirt - 10.0f), br_sub_.Get());
    }

    return rt_->EndDraw();
}

void WheelOverlay::Render(const WheelRenderState& state) {
    if (!hwnd_ || !mem_dc_) return;
    if (!state.visible) {
        Hide();
        return;
    }

    if (!rt_ && !CreateRenderTargetResources()) {
        HD2_DLOG("D2D", "Render skipped: failed to create D2D render target");
        return;
    }

    HRESULT hr = DrawFrame(state);
    if (hr == D2DERR_RECREATE_TARGET) {
        HD2_DLOG("D2D", "D2DERR_RECREATE_TARGET received, recreating D2D render target");
        if (CreateRenderTargetResources()) {
            hr = DrawFrame(state);
        }
    }
    if (FAILED(hr)) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(hr));
        HD2_DLOG("D2D", std::string("DrawFrame failed: ") + buf);
        return;
    }

    POINT pt_dst{win_x_, win_y_};
    SIZE sz{win_w_, win_h_};
    POINT pt_src{0, 0};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;

    UpdateLayeredWindow(hwnd_, nullptr, &pt_dst, &sz, mem_dc_, &pt_src, 0, &bf, ULW_ALPHA);
    if (!visible_) {
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        visible_ = true;
    }
    SetWindowPos(hwnd_, HWND_TOPMOST, win_x_, win_y_, win_w_, win_h_,
                 SWP_NOACTIVATE | SWP_NOSENDCHANGING);
}

void WheelOverlay::Shutdown() {
    Hide();
    ReleaseBackbuffer();
    DiscardRenderTargetResources();
    font_center_title_.Reset();
    font_center_code_.Reset();
    font_sector_.Reset();
    font_badge_.Reset();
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
