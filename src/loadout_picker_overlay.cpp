#include "loadout_picker_overlay.hpp"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace hd2 {

namespace {

constexpr wchar_t kLoadoutPickerClassName[] = L"HD2StratagemLoadoutPickerOverlayWnd";
#ifndef WDA_EXCLUDEFROMCAPTURE
constexpr DWORD kWdaExcludeFromCapture = 0x00000011u;
#else
constexpr DWORD kWdaExcludeFromCapture = WDA_EXCLUDEFROMCAPTURE;
#endif

D2D1_COLOR_F CategoryBorderColor(StratagemColor c, float alpha) {
    switch (c) {
        case StratagemColor::Red:    return D2D1::ColorF(0.95f, 0.34f, 0.28f, alpha);
        case StratagemColor::Blue:   return D2D1::ColorF(0.28f, 0.72f, 0.96f, alpha);
        case StratagemColor::Green:  return D2D1::ColorF(0.32f, 0.85f, 0.46f, alpha);
        case StratagemColor::Yellow: return D2D1::ColorF(0.98f, 0.82f, 0.22f, alpha);
        default:                     return D2D1::ColorF(0.55f, 0.60f, 0.70f, alpha);
    }
}

RECT ResolvePickerTargetRect(HWND ref_wnd) {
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

LoadoutPickerOverlay::~LoadoutPickerOverlay() {
    Shutdown();
}

int LoadoutPickerOverlay::ComputeNextIndex(int current, int delta, int count) noexcept {
    if (count <= 0) return -1;
    if (current < 0 || current >= count) {
        return (delta < 0) ? (count - 1) : 0;
    }
    int next = (current + delta) % count;
    if (next < 0) next += count;
    return next;
}

int LoadoutPickerOverlay::ClampScrollOffset(int scroll, int count, int max_visible) noexcept {
    if (count <= max_visible || max_visible <= 0) return 0;
    return std::clamp(scroll, 0, count - max_visible);
}

int LoadoutPickerOverlay::ComputeScrollOffset(int selected, int current_scroll, int count, int max_visible) noexcept {
    if (count <= max_visible || max_visible <= 0) return 0;
    const int max_off = count - max_visible;
    int off = std::clamp(current_scroll, 0, max_off);
    if (selected < 0) return off;
    if (selected < off) {
        off = selected;
    } else if (selected >= off + max_visible) {
        off = selected - max_visible + 1;
    }
    return std::clamp(off, 0, max_off);
}

int LoadoutPickerOverlay::MapNumberVkToSlot(UINT vk) noexcept {
    if (vk >= '1' && vk <= '9') return static_cast<int>(vk - '1');
    if (vk >= VK_NUMPAD1 && vk <= VK_NUMPAD9) return static_cast<int>(vk - VK_NUMPAD1);
    return -1;
}

LRESULT CALLBACK LoadoutPickerOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<LoadoutPickerOverlay*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = reinterpret_cast<LoadoutPickerOverlay*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return ::DefWindowProcW(hwnd, msg, wp, lp);
    }

    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_SETCURSOR:
            ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        case WM_MOUSEMOVE:
            if (self && self->visible_) {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                if (mx == self->last_mouse_x_ && my == self->last_mouse_y_) return 0;
                self->last_mouse_x_ = mx;
                self->last_mouse_y_ = my;
                const int idx = self->HitTestRow(mx, my);
                if (idx >= 0 && idx != self->last_hover_index_) {
                    self->last_hover_index_ = idx;
                    if (self->cb_.on_hover_index) self->cb_.on_hover_index(idx);
                }
            }
            return 0;
        case WM_LBUTTONDOWN:
            if (self && self->visible_) {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                const int idx = self->HitTestRow(mx, my);
                if (idx >= 0) {
                    self->pressed_index_ = idx;
                    if (idx != self->last_hover_index_) {
                        self->last_hover_index_ = idx;
                        if (self->cb_.on_hover_index) self->cb_.on_hover_index(idx);
                    }
                    ::SetCapture(hwnd);
                }
            }
            return 0;
        case WM_LBUTTONUP:
            if (self && self->visible_) {
                const int pressed = self->pressed_index_;
                self->pressed_index_ = -1;
                if (::GetCapture() == hwnd) ::ReleaseCapture();
                if (pressed >= 0) {
                    const int idx = self->HitTestRow(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                    // Trigger on LBUTTONUP (never LBUTTONDOWN) so physical VK_LBUTTON is guaranteed
                    // released before AutoEquip's first SendInput(LEFTDOWN) and LBUTTONUP never leaks
                    // through to helldivers2.exe!
                    if (idx == pressed && self->cb_.on_click_index) {
                        self->cb_.on_click_index(idx);
                    }
                }
            }
            return 0;
        case WM_RBUTTONDOWN:
            if (self && self->visible_) {
                self->rmb_pressed_ = true;
                ::SetCapture(hwnd);
            }
            return 0;
        case WM_RBUTTONUP:
            if (self && self->visible_) {
                const bool was_rmb = self->rmb_pressed_;
                self->rmb_pressed_ = false;
                if (::GetCapture() == hwnd) ::ReleaseCapture();
                if (was_rmb && self->cb_.on_cancel) self->cb_.on_cancel();
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (self) {
                self->pressed_index_ = -1;
                self->rmb_pressed_ = false;
            }
            return 0;
        case WM_MOUSEWHEEL:
            if (self && self->visible_) {
                const short wheel_delta = GET_WHEEL_DELTA_WPARAM(wp);
                if (wheel_delta != 0 && self->cb_.on_wheel_scroll) {
                    self->wheel_accum_ += static_cast<int>(wheel_delta);
                    int steps = 0;
                    while (self->wheel_accum_ >= WHEEL_DELTA) {
                        self->wheel_accum_ -= WHEEL_DELTA;
                        --steps;  // Wheel up -> scroll toward top (smaller offset)
                    }
                    while (self->wheel_accum_ <= -WHEEL_DELTA) {
                        self->wheel_accum_ += WHEEL_DELTA;
                        ++steps;  // Wheel down -> scroll toward bottom (larger offset)
                    }
                    if (steps != 0) {
                        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                        ::ScreenToClient(hwnd, &pt);
                        const int vis_slot = self->HitTestVisualSlot(pt.x, pt.y);
                        self->cb_.on_wheel_scroll(steps, vis_slot);
                    }
                }
            }
            return 0;
        default:
            return ::DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool LoadoutPickerOverlay::CreateRenderTarget() {
    if (!d2d_factory_) return false;
    bitmap_cache_.clear();
    rt_.Reset();
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    return SUCCEEDED(d2d_factory_->CreateDCRenderTarget(&props, &rt_));
}

bool LoadoutPickerOverlay::Initialize(HINSTANCE hinst, LoadoutPickerCallbacks cb, std::string& err_out) {
    hinst_ = hinst;
    cb_ = std::move(cb);

    if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_factory_.GetAddressOf()))) {
        err_out = "LoadoutPicker D2D1CreateFactory failed";
        return false;
    }
    if (FAILED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                     reinterpret_cast<IUnknown**>(dwrite_factory_.GetAddressOf())))) {
        err_out = "LoadoutPicker DWriteCreateFactory failed";
        Shutdown();
        return false;
    }
    if (!CreateRenderTarget()) {
        err_out = "LoadoutPicker CreateDCRenderTarget failed";
        Shutdown();
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &LoadoutPickerOverlay::WndProc;
    wc.hInstance = hinst_;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kLoadoutPickerClassName;
    if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        err_out = "RegisterClassExW for loadout picker failed";
        Shutdown();
        return false;
    }
    class_registered_ = true;

    // Deliberately omit WS_EX_TRANSPARENT so the player can hover & click preset rows directly in the
    // Hellpod screen while WS_EX_NOACTIVATE guarantees zero focus steal from helldivers2.exe.
    const DWORD ex = WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    hwnd_ = ::CreateWindowExW(ex, kLoadoutPickerClassName, L"HD2 Loadout Quick-Pick", WS_POPUP,
                              0, 0, 620, 320, nullptr, nullptr, hinst_, this);
    if (!hwnd_) {
        err_out = "CreateWindowExW for loadout picker failed";
        Shutdown();
        return false;
    }

    ::SetWindowDisplayAffinity(hwnd_, kWdaExcludeFromCapture);
    return true;
}

void LoadoutPickerOverlay::Shutdown() {
    Hide();
    bitmap_cache_.clear();
    ReleaseBackbuffer();
    fmt_title_.Reset();
    fmt_row_name_.Reset();
    fmt_row_sub_.Reset();
    fmt_badge_.Reset();
    fmt_keycap_.Reset();
    fmt_hint_.Reset();
    fmt_mono_.Reset();
    rt_.Reset();
    dwrite_factory_.Reset();
    d2d_factory_.Reset();
    if (hwnd_) {
        ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (class_registered_ && hinst_) {
        ::UnregisterClassW(kLoadoutPickerClassName, hinst_);
        class_registered_ = false;
    }
}

void LoadoutPickerOverlay::ClearBitmapCache() {
    bitmap_cache_.clear();
}

bool LoadoutPickerOverlay::EnsureBackbuffer(int width, int height) {
    if (width <= 0 || height <= 0) return false;
    if (mem_dc_ && dib_ && dib_bits_ && width_ == width && height_ == height) return true;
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

void LoadoutPickerOverlay::ReleaseBackbuffer() {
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

bool LoadoutPickerOverlay::EnsureTextFormats(float scale) {
    if (!dwrite_factory_) return false;
    if (fmt_title_ && fmt_row_name_ && fmt_row_sub_ && fmt_badge_ &&
        fmt_keycap_ && fmt_hint_ && fmt_mono_ && std::fabs(text_scale_ - scale) < 0.02f) {
        return true;
    }

    fmt_title_.Reset();
    fmt_row_name_.Reset();
    fmt_row_sub_.Reset();
    fmt_badge_.Reset();
    fmt_keycap_.Reset();
    fmt_hint_.Reset();
    fmt_mono_.Reset();

    auto make_fmt = [&](float base_px, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align,
                        bool with_ellipsis, Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dwrite_factory_->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr, weight,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                std::max(10.0f, base_px * scale), L"zh-CN", &out))) {
            return false;
        }
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (with_ellipsis) {
            DWRITE_TRIMMING trim{};
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(dwrite_factory_->CreateEllipsisTrimmingSign(out.Get(), &ellipsis))) {
                out->SetTrimming(&trim, ellipsis.Get());
            }
        }
        return true;
    };

    if (!make_fmt(17.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true, fmt_title_) ||
        !make_fmt(15.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true, fmt_row_name_) ||
        !make_fmt(11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true, fmt_row_sub_) ||
        !make_fmt(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false, fmt_badge_) ||
        !make_fmt(13.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false, fmt_keycap_) ||
        !make_fmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, true, fmt_hint_) ||
        !make_fmt(12.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, false, fmt_mono_)) {
        return false;
    }

    text_scale_ = scale;
    return true;
}

uint64_t LoadoutPickerOverlay::ComputeIconSignature(const BgraImage& img) {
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

ID2D1Bitmap* LoadoutPickerOverlay::GetOrCreateIconBitmap(const std::string& key, const BgraImage& img) {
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

int LoadoutPickerOverlay::HitTestRow(int x, int y) const {
    for (const auto& r : hit_rows_) {
        if (x >= r.rc.left && x < r.rc.right && y >= r.rc.top && y < r.rc.bottom) {
            return r.preset_index;
        }
    }
    return -1;
}

int LoadoutPickerOverlay::HitTestVisualSlot(int x, int y) const {
    for (size_t i = 0; i < hit_rows_.size(); ++i) {
        const auto& r = hit_rows_[i];
        if (x >= r.rc.left && x < r.rc.right && y >= r.rc.top && y < r.rc.bottom) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool LoadoutPickerOverlay::PaintToBackbuffer(const LoadoutPickerViewState& state, float scale) {
    if (!d2d_factory_ || !mem_dc_ || !dib_bits_ || width_ <= 0 || height_ <= 0) return false;
    if (!EnsureTextFormats(scale)) return false;

    hit_rows_.clear();
    const bool en = IsEnglish(state.language);
    const int total = static_cast<int>(state.presets.size());
    const int visible_rows = std::max(1, std::min(total, kMaxVisibleRows));
    const int scroll = ClampScrollOffset(state.scroll_offset, total, kMaxVisibleRows);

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
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_border;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_gold;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_row;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_row_sel;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_row_border;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_text;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_muted;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_keycap;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_active_bg;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_active_txt;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_icon_bg;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_cat;

        if (FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(11.0f / 255.0f, 15.0f / 255.0f, 24.0f / 255.0f, 0.94f), &br_bg)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(250.0f / 255.0f, 204.0f / 255.0f, 21.0f / 255.0f, 0.65f), &br_border)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(250.0f / 255.0f, 204.0f / 255.0f, 21.0f / 255.0f, 1.0f), &br_gold)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(20.0f / 255.0f, 26.0f / 255.0f, 38.0f / 255.0f, 0.92f), &br_row)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(250.0f / 255.0f, 204.0f / 255.0f, 21.0f / 255.0f, 0.14f), &br_row_sel)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), &br_row_border)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.98f), &br_text)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(0.62f, 0.69f, 0.80f, 0.95f), &br_muted)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(28.0f / 255.0f, 36.0f / 255.0f, 52.0f / 255.0f, 0.95f), &br_keycap)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(74.0f / 255.0f, 222.0f / 255.0f, 128.0f / 255.0f, 0.18f), &br_active_bg)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(74.0f / 255.0f, 222.0f / 255.0f, 128.0f / 255.0f, 0.98f), &br_active_txt)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(11.0f / 255.0f, 14.0f / 255.0f, 20.0f / 255.0f, 0.95f), &br_icon_bg)) ||
            FAILED(rt_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &br_cat))) {
            if (attempt == 0 && CreateRenderTarget()) continue;
            return false;
        }

        const float fw = static_cast<float>(width_);
        const float fh = static_cast<float>(height_);
        const float pad = 4.0f * scale;
        const float inner_pad = 16.0f * scale;
        const float header_h = 46.0f * scale;
        const float footer_h = 34.0f * scale;
        const float row_h = 62.0f * scale;
        const float row_gap = 8.0f * scale;

        rt_->BeginDraw();
        rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        rt_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        // Main tactical panel
        const auto panel_rr = D2D1::RoundedRect(
            D2D1::RectF(pad, pad, fw - pad, fh - pad), 10.0f * scale, 10.0f * scale);
        rt_->FillRoundedRectangle(panel_rr, br_bg.Get());
        rt_->DrawRoundedRectangle(panel_rr, br_border.Get(), std::max(1.4f, 1.6f * scale));

        // Header bar: left gold accent stripe + title + count chip
        const float hdr_top = pad + 8.0f * scale;
        const auto stripe = D2D1::RoundedRect(
            D2D1::RectF(pad + inner_pad, hdr_top + 6.0f * scale,
                        pad + inner_pad + 4.5f * scale, hdr_top + 30.0f * scale),
            2.2f * scale, 2.2f * scale);
        rt_->FillRoundedRectangle(stripe, br_gold.Get());

        const std::wstring title = en ? L"Hellpod Loadout Quick-Pick" : L"空投舱配装快选";
        const float chip_w = 88.0f * scale;
        const D2D1_RECT_F title_rc = D2D1::RectF(
            pad + inner_pad + 13.0f * scale, hdr_top,
            fw - pad - inner_pad - chip_w - 10.0f * scale, hdr_top + 36.0f * scale);
        rt_->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()),
                       fmt_title_.Get(), title_rc, br_gold.Get());

        const D2D1_RECT_F chip_rc = D2D1::RectF(
            fw - pad - inner_pad - chip_w, hdr_top + 6.0f * scale,
            fw - pad - inner_pad, hdr_top + 30.0f * scale);
        const auto chip_rr = D2D1::RoundedRect(chip_rc, 5.0f * scale, 5.0f * scale);
        rt_->FillRoundedRectangle(chip_rr, br_keycap.Get());
        rt_->DrawRoundedRectangle(chip_rr, br_row_border.Get(), 1.0f);
        const std::wstring count_lbl = en
                                           ? (std::to_wstring(total) + L" presets")
                                           : (std::to_wstring(total) + L" 套方案");
        rt_->DrawTextW(count_lbl.c_str(), static_cast<UINT32>(count_lbl.size()),
                       fmt_badge_.Get(), chip_rc, br_muted.Get());

        // Header divider
        const float list_top = pad + header_h + 6.0f * scale;
        rt_->DrawLine(D2D1::Point2F(pad + inner_pad, list_top - 6.0f * scale),
                      D2D1::Point2F(fw - pad - inner_pad, list_top - 6.0f * scale),
                      br_row_border.Get(), 1.0f);

        // Preset rows
        const float icon_sz = 44.0f * scale;
        const float icon_gap = 6.0f * scale;
        const float icons_total_w = icon_sz * 4.0f + icon_gap * 3.0f;
        const float keycap_sz = 28.0f * scale;

        hit_rows_.reserve(static_cast<size_t>(visible_rows));
        for (int vi = 0; vi < visible_rows; ++vi) {
            const int idx = scroll + vi;
            if (idx >= total) break;
            const auto& p = state.presets[static_cast<size_t>(idx)];
            const bool selected = (idx == state.selected_index);

            const float ry0 = list_top + static_cast<float>(vi) * (row_h + row_gap);
            const float ry1 = ry0 + row_h;
            const float rx0 = pad + inner_pad;
            const float rx1 = fw - pad - inner_pad;

            hit_rows_.push_back(RowHitRect{
                idx,
                RECT{static_cast<LONG>(std::floor(rx0)), static_cast<LONG>(std::floor(ry0)),
                     static_cast<LONG>(std::ceil(rx1)), static_cast<LONG>(std::ceil(ry1))},
            });

            const auto row_rr = D2D1::RoundedRect(D2D1::RectF(rx0, ry0, rx1, ry1), 8.0f * scale, 8.0f * scale);
            rt_->FillRoundedRectangle(row_rr, selected ? br_row_sel.Get() : br_row.Get());
            rt_->DrawRoundedRectangle(row_rr, selected ? br_gold.Get() : br_row_border.Get(),
                                      selected ? std::max(1.5f, 1.8f * scale) : 1.0f);

            // Keycap badge [1]..[9] (or bullet if beyond 9)
            const float kx0 = rx0 + 10.0f * scale;
            const float ky0 = ry0 + (row_h - keycap_sz) * 0.5f;
            const D2D1_RECT_F kc_rc = D2D1::RectF(kx0, ky0, kx0 + keycap_sz, ky0 + keycap_sz);
            const auto kc_rr = D2D1::RoundedRect(kc_rc, 5.0f * scale, 5.0f * scale);
            rt_->FillRoundedRectangle(kc_rr, selected ? br_gold.Get() : br_keycap.Get());
            if (!selected) {
                rt_->DrawRoundedRectangle(kc_rr, br_row_border.Get(), 1.0f);
            }
            const std::wstring kc_txt = (idx < 9) ? std::to_wstring(idx + 1) : L"•";
            rt_->DrawTextW(kc_txt.c_str(), static_cast<UINT32>(kc_txt.size()), fmt_keycap_.Get(),
                           kc_rc, selected ? br_icon_bg.Get() : br_text.Get());

            // 4 Stratagem Icons on the right side of the row
            const float icons_x0 = rx1 - 10.0f * scale - icons_total_w;
            const float icon_y0 = ry0 + (row_h - icon_sz) * 0.5f;
            for (int si = 0; si < 4; ++si) {
                const auto& sl = p.slots[static_cast<size_t>(si)];
                const float ix0 = icons_x0 + static_cast<float>(si) * (icon_sz + icon_gap);
                const D2D1_RECT_F irc = D2D1::RectF(ix0, icon_y0, ix0 + icon_sz, icon_y0 + icon_sz);
                const auto irr = D2D1::RoundedRect(irc, 5.0f * scale, 5.0f * scale);
                rt_->FillRoundedRectangle(irr, br_icon_bg.Get());

                if (sl.icon && !sl.icon->Empty()) {
                    if (ID2D1Bitmap* bmp = GetOrCreateIconBitmap(sl.stratagem_id, *sl.icon)) {
                        const D2D1_RECT_F inner_rc = D2D1::RectF(
                            irc.left + 1.5f, irc.top + 1.5f, irc.right - 1.5f, irc.bottom - 1.5f);
                        rt_->DrawBitmap(bmp, inner_rc, 0.98f);
                    }
                    br_cat->SetColor(CategoryBorderColor(sl.color, selected ? 0.95f : 0.72f));
                    rt_->DrawRoundedRectangle(irr, br_cat.Get(), 1.4f);
                } else if (!sl.stratagem_id.empty()) {
                    br_cat->SetColor(CategoryBorderColor(sl.color, 0.22f));
                    rt_->FillRoundedRectangle(irr, br_cat.Get());
                    br_cat->SetColor(CategoryBorderColor(sl.color, 0.80f));
                    rt_->DrawRoundedRectangle(irr, br_cat.Get(), 1.3f);
                    const std::wstring mono = sl.short_name.empty() ? L"?" : sl.short_name.substr(0, en ? 2u : 1u);
                    rt_->DrawTextW(mono.c_str(), static_cast<UINT32>(mono.size()), fmt_mono_.Get(), irc, br_cat.Get());
                } else {
                    rt_->DrawRoundedRectangle(irr, br_row_border.Get(), 1.0f);
                    const wchar_t* dash = L"—";
                    rt_->DrawTextW(dash, 1, fmt_mono_.Get(), irc, br_muted.Get());
                }
            }

            // Preset name + active tag + 4-slot summary in the middle column
            const float text_x0 = kx0 + keycap_sz + 12.0f * scale;
            const float text_x1 = icons_x0 - 12.0f * scale;
            float name_x1 = text_x1;
            if (p.is_active) {
                const float tag_w = (en ? 54.0f : 44.0f) * scale;
                const float tag_h = 19.0f * scale;
                const D2D1_RECT_F tag_rc = D2D1::RectF(
                    text_x1 - tag_w, ry0 + 9.0f * scale,
                    text_x1, ry0 + 9.0f * scale + tag_h);
                const auto tag_rr = D2D1::RoundedRect(tag_rc, 4.0f * scale, 4.0f * scale);
                rt_->FillRoundedRectangle(tag_rr, br_active_bg.Get());
                const wchar_t* active_lbl = en ? L"ACTIVE" : L"当前";
                rt_->DrawTextW(active_lbl, static_cast<UINT32>(wcslen(active_lbl)),
                               fmt_badge_.Get(), tag_rc, br_active_txt.Get());
                name_x1 = tag_rc.left - 8.0f * scale;
            }
            if (name_x1 > text_x0 + 20.0f) {
                const D2D1_RECT_F name_rc = D2D1::RectF(text_x0, ry0 + 6.0f * scale, name_x1, ry0 + 32.0f * scale);
                rt_->DrawTextW(p.name.c_str(), static_cast<UINT32>(p.name.size()), fmt_row_name_.Get(),
                               name_rc, selected ? br_gold.Get() : br_text.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            const std::wstring sub = !p.summary.empty()
                                         ? p.summary
                                         : (en ? L"(Empty preset — edit in Settings)" : L"（空配装方案 — 请在设置面板配置）");
            const D2D1_RECT_F sub_rc = D2D1::RectF(text_x0, ry0 + 32.0f * scale, text_x1, ry1 - 6.0f * scale);
            rt_->DrawTextW(sub.c_str(), static_cast<UINT32>(sub.size()), fmt_row_sub_.Get(),
                           sub_rc, br_muted.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Scroll indicator bar on the right edge if total > kMaxVisibleRows
        if (total > kMaxVisibleRows) {
            const float list_h = static_cast<float>(visible_rows) * row_h + static_cast<float>(visible_rows - 1) * row_gap;
            const float track_x = fw - pad - 8.0f * scale;
            const float thumb_h = std::max(18.0f * scale, list_h * (static_cast<float>(kMaxVisibleRows) / static_cast<float>(total)));
            const float max_scroll = static_cast<float>(total - kMaxVisibleRows);
            const float thumb_y = list_top + (list_h - thumb_h) * (static_cast<float>(scroll) / std::max(1.0f, max_scroll));
            rt_->DrawLine(D2D1::Point2F(track_x, list_top), D2D1::Point2F(track_x, list_top + list_h), br_row_border.Get(), 3.0f);
            rt_->DrawLine(D2D1::Point2F(track_x, thumb_y), D2D1::Point2F(track_x, thumb_y + thumb_h), br_gold.Get(), 3.0f);
        }

        // Footer hint bar
        const float foot_y0 = fh - pad - footer_h;
        rt_->DrawLine(D2D1::Point2F(pad + inner_pad, foot_y0),
                      D2D1::Point2F(fw - pad - inner_pad, foot_y0),
                      br_row_border.Get(), 1.0f);
        const std::wstring hint = en
                                      ? L"1-9 or Click to Auto-Equip  ·  Wheel Scroll  ·  ↑↓ / Enter  ·  Esc / RMB Cancel"
                                      : L"按 1-9 或点击选装  ·  滚轮翻页  ·  ↑↓ / Enter  ·  Esc / 右键取消";
        const D2D1_RECT_F hint_rc = D2D1::RectF(pad + inner_pad, foot_y0 + 3.0f * scale,
                                                fw - pad - inner_pad, fh - pad - 3.0f * scale);
        rt_->DrawTextW(hint.c_str(), static_cast<UINT32>(hint.size()), fmt_hint_.Get(),
                       hint_rc, br_muted.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        const HRESULT end_hr = rt_->EndDraw();
        if (SUCCEEDED(end_hr)) return true;
        if (end_hr == D2DERR_RECREATE_TARGET) {
            if (!CreateRenderTarget()) return false;
            continue;
        }
        return false;
    }
    return false;
}

bool LoadoutPickerOverlay::Show(HWND ref_wnd, const LoadoutPickerViewState& state) {
    if (!hwnd_) return false;

    const RECT target = ResolvePickerTargetRect(ref_wnd);
    const int target_w = std::max(320, static_cast<int>(target.right - target.left));
    const int target_h = std::max(240, static_cast<int>(target.bottom - target.top));

    const float scale = std::clamp(static_cast<float>(target_h) / 1080.0f, 0.85f, 1.50f);
    const int visible_rows = std::max(1, std::min(static_cast<int>(state.presets.size()), kMaxVisibleRows));
    const float raw_h = (4.0f * 2.0f + 46.0f + 12.0f +
                         static_cast<float>(visible_rows) * 62.0f +
                         static_cast<float>(std::max(0, visible_rows - 1)) * 8.0f +
                         12.0f + 34.0f) * scale;
    const int w = std::min(target_w - 40, static_cast<int>(std::lround(630.0f * scale)));
    const int h = std::min(target_h - 40, static_cast<int>(std::lround(raw_h)));
    if (!EnsureBackbuffer(w, h)) return false;
    if (!PaintToBackbuffer(state, scale)) return false;

    const int x = target.left + (target_w - w) / 2;
    const int y = target.top + (target_h - h) / 2;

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
    last_hover_index_ = state.selected_index;
    if (!visible_) {
        pressed_index_ = -1;
        rmb_pressed_ = false;
        wheel_accum_ = 0;
        last_mouse_x_ = -99999;
        last_mouse_y_ = -99999;
        ::SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_SHOWWINDOW);
        visible_ = true;
    }
    return true;
}

void LoadoutPickerOverlay::Hide() {
    if (hwnd_ && ::GetCapture() == hwnd_) {
        ::ReleaseCapture();
    }
    if (hwnd_ && visible_) {
        ::ShowWindow(hwnd_, SW_HIDE);
    }
    visible_ = false;
    last_hover_index_ = -1;
    pressed_index_ = -1;
    rmb_pressed_ = false;
    last_mouse_x_ = -99999;
    last_mouse_y_ = -99999;
    wheel_accum_ = 0;
    hit_rows_.clear();
}

}  // namespace hd2
