#pragma once

#include "types.hpp"

#include <d2d1.h>
#include <dwrite.h>
#include <windows.h>
#include <wrl/client.h>

#include <string>
#include <vector>

namespace hd2 {

struct WheelRenderState {
    bool visible = false;
    std::vector<WheelItem> items;
    WheelMathResult math{};
    float max_radius_px = 128.0f;
    float scale = 1.0f;
    float opacity = 0.88f;
    UiLanguage language = UiLanguage::ZhCn;
    std::wstring mode_badge;
    std::wstring hint_text;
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

    bool IsWindowShown() const { return hwnd_shown_; }
    bool IsWheelPainted() const { return wheel_painted_; }
    int WindowX() const { return win_x_; }
    int WindowY() const { return win_y_; }
    int WindowWidth() const { return win_w_; }
    int WindowHeight() const { return win_h_; }
    DWORD LastUpdateError() const { return last_ulw_error_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool EnsureBackbuffer(int width, int height);
    void ReleaseBackbuffer();
    bool CommitLayeredSurface(bool ensure_shown, BYTE const_alpha);
    bool CommitTransparentStandby(bool ensure_shown);
    D2D1_COLOR_F CategoryAccent(StratagemColor c, float alpha) const;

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
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_sector_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_sector_en_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_badge_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_badge_en_;
};

}  // namespace hd2
