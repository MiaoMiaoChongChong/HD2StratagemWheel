#pragma once

#include "types.hpp"

#include <d2d1.h>
#include <dwrite.h>
#include <windows.h>
#include <wrl/client.h>

#include <string>
#include <unordered_map>
#include <vector>

namespace hd2 {

struct WheelRenderState {
    bool visible = false;
    const std::vector<WheelItem>* items = nullptr;
    WheelMathResult math{};
    float max_radius_px = 128.0f;
    float scale = 1.0f;
    float opacity = 0.88f;
    UiLanguage language = UiLanguage::ZhCn;
    WheelSyncState sync_state = WheelSyncState::StaticReady;
    bool disruptor_active = false;
    bool disruptor_auto_defer_enabled = true;
    float disruptor_safe_frac = -1.0f;  // [0, 1] remaining fraction of ~1.76s clean Disruptor window; < 0 when unlocked
    bool sync_items_changed = false;
    float scan_anim_phase = 0.0f;       // [0, 1) continuous revolution phase while Scanning
    float sync_pulse_progress = -1.0f;  // [0, 1) lock-on confirmation wave after Synced; < 0 when finished
    std::wstring mode_badge;
    std::wstring hint_text;
    std::wstring deadzone_hint;  // Optional: overrides default center deadzone text when non-empty
};

class WheelOverlay {
public:
    WheelOverlay() = default;
    ~WheelOverlay();

    WheelOverlay(const WheelOverlay&) = delete;
    WheelOverlay& operator=(const WheelOverlay&) = delete;

    bool Initialize(HINSTANCE hinst, std::string& err_out);
    void Shutdown();

    void CenterOnMonitorOf(HWND ref_wnd, float user_scale);
    bool OverlapsHudRoi(HWND ref_wnd, float width_ratio = 0.26f, float height_ratio = 0.66f) const;
    bool ArmStandby(HWND ref_wnd, float user_scale);
    bool Render(const WheelRenderState& state);
    bool ClearToTransparent();
    void Hide();
    void ClearBitmapCache();

    bool IsWindowShown() const { return hwnd_shown_; }
    bool IsWheelPainted() const { return wheel_painted_; }
    int WindowX() const { return win_x_; }
    int WindowY() const { return win_y_; }
    int WindowWidth() const { return win_w_; }
    int WindowHeight() const { return win_h_; }
    DWORD LastUpdateError() const { return last_ulw_error_; }

private:
    struct CachedIconBitmap {
        uint64_t sig = 0;
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bmp;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool CreateRenderTargetAndBrushes();
    bool EnsureBackbuffer(int width, int height);
    void ReleaseBackbuffer();
    bool CommitLayeredSurface(bool ensure_shown, BYTE const_alpha);
    bool CommitTransparentStandby(bool ensure_shown);
    D2D1_COLOR_F CategoryAccent(StratagemColor c, float alpha) const;
    ID2D1Bitmap* GetOrCreateIconBitmap(const std::string& key, const BgraImage& img);
    ID2D1PathGeometry* GetOrCreateWedgeGeometry(int n, int active, float cx, float cy, float inner_r, float outer_r);
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> BuildStaticArcGeometry(float cx, float cy, float radius,
                                                                     float start_rad, float sweep_rad) const;
    ID2D1PathGeometry* GetOrCreateArcGeometry(float cx, float cy, float radius,
                                              float start_rad, float sweep_rad);
    static uint64_t ComputeIconSignature(const BgraImage& img);

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    bool class_registered_ = false;
    bool hwnd_shown_ = false;
    bool wheel_painted_ = false;
    bool geometry_dirty_ = true;
    DWORD last_ulw_error_ = 0;

    int win_x_ = 0;
    int win_y_ = 0;
    int win_w_ = 640;
    int win_h_ = 640;

    HDC mem_dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ old_bmp_ = nullptr;
    void* dib_bits_ = nullptr;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_factory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> rt_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_factory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_center_title_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_center_title_en_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_center_code_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_center_code_compact_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_sector_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_sector_compact_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_sector_en_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_sector_en_compact_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_badge_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_badge_en_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_cd_timer_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_cd_timer_compact_;

    // Reusable D2D brushes, cached active wedge & icon bitmap cache (avoids per-frame COM allocations during 40Hz mouse sweep).
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_disc_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_center_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_line_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_gold_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_text_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_sub_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_pill_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_hi_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_hi_edge_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_cat_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_fill_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_cd_veil_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_ptr_subtle_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_ptr_glow_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_sync_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_sync_glow_;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> stroke_style_round_;

    Microsoft::WRL::ComPtr<ID2D1PathGeometry> cached_wedge_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> scan_arc_glow_;
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> scan_arc_core_;
    int cached_wedge_n_ = 0;
    int cached_wedge_active_ = -1;
    float cached_wedge_cx_ = 0.0f;
    float cached_wedge_cy_ = 0.0f;

    std::unordered_map<std::string, CachedIconBitmap> bitmap_cache_;
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID2D1PathGeometry>> arc_geo_cache_;
};

}  // namespace hd2
