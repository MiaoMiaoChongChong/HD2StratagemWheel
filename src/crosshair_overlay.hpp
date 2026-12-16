#pragma once

#include "types.hpp"

#include <d2d1.h>
#include <windows.h>
#include <wrl/client.h>

#include <string>

namespace hd2 {

class CrosshairOverlay {
public:
    CrosshairOverlay() = default;
    ~CrosshairOverlay();

    CrosshairOverlay(const CrosshairOverlay&) = delete;
    CrosshairOverlay& operator=(const CrosshairOverlay&) = delete;

    bool Initialize(HINSTANCE hinst, std::string& err_out);
    void Shutdown();

    // Positions the tiny 128x128 layered window centered on ref_wnd's client area (or monitor).
    void CenterOn(HWND ref_wnd, int offset_x, int offset_y);

    // Arms persistent WS_VISIBLE transparent standby (SourceConstantAlpha=0) while HD2 is foreground.
    bool ArmStandby(HWND ref_wnd, const CrosshairConfig& cfg);

    // Shows the crosshair (re-rendering the static DIB only if visual parameters changed).
    bool ShowCrosshair(HWND ref_wnd, const CrosshairConfig& cfg);

    // Flips SourceConstantAlpha=0 without ShowWindow(SW_HIDE) so VRR/DirectFlip stays smooth.
    bool ClearToTransparent();

    // Fully hides the window when disabled or when HD2 is no longer foreground.
    void Hide();

    bool IsWindowShown() const { return hwnd_shown_; }
    bool IsAlphaVisible() const { return alpha_visible_; }
    int WindowX() const { return win_x_; }
    int WindowY() const { return win_y_; }
    DWORD LastUpdateError() const { return last_ulw_error_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool CreateRenderTargetAndBrushes();
    bool EnsureBackbuffer();
    void ReleaseBackbuffer();
    bool PaintToBackbuffer(const CrosshairConfig& cfg);
    bool CommitSurface(bool ensure_shown, BYTE const_alpha);
    static D2D1_COLOR_F ParseHexColor(std::string_view hex, float alpha);
    static bool VisualsEqual(const CrosshairConfig& a, const CrosshairConfig& b);

    static constexpr int kSize = 128;

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    bool class_registered_ = false;
    bool hwnd_shown_ = false;
    bool alpha_visible_ = false;
    bool surface_painted_ = false;
    bool geometry_dirty_ = true;
    BYTE last_const_alpha_ = 0;
    DWORD last_ulw_error_ = 0;

    int win_x_ = 0;
    int win_y_ = 0;
    CrosshairConfig painted_cfg_{};

    HDC mem_dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ old_bmp_ = nullptr;
    void* dib_bits_ = nullptr;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_factory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> rt_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_fg_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br_outline_;
};

}  // namespace hd2
