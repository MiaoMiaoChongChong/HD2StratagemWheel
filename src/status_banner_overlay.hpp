#pragma once

#include <d2d1.h>
#include <dwrite.h>
#include <windows.h>
#include <wrl/client.h>

#include <string>

namespace hd2 {

enum class StatusBannerTone : uint8_t {
    Active = 0,   // Tactical yellow: auto-equip in progress, do not move mouse/keyboard
    Success = 1,  // Tactical green: completed cleanly
    Warning = 2,  // Tactical amber/coral: cancelled, partial, or failed
};

struct StatusBannerState {
    StatusBannerTone tone = StatusBannerTone::Active;
    std::wstring title;        // Primary warning headline
    std::wstring detail;       // Live step status line
    std::wstring cancel_hint;  // Right-aligned abort hint (e.g., "Esc / 动鼠标随时中止")
    int step_done = 0;
    int step_total = 0;
};

// Pure-software Direct2D + DirectWrite click-through tactical banner shown at the top-center of the
// game window during Hellpod Auto-Equip. Uses WDA_EXCLUDEFROMCAPTURE so GDI/DXGI screen capture
// never sees the banner, and WS_EX_NOACTIVATE | WS_EX_TRANSPARENT so it never steals focus or clicks.
class StatusBannerOverlay {
public:
    StatusBannerOverlay() = default;
    ~StatusBannerOverlay();

    StatusBannerOverlay(const StatusBannerOverlay&) = delete;
    StatusBannerOverlay& operator=(const StatusBannerOverlay&) = delete;

    bool Initialize(HINSTANCE hinst, std::string& err_out);
    void Shutdown();

    bool Show(HWND ref_wnd, const StatusBannerState& state);
    void Hide();

    bool IsVisible() const { return visible_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool CreateRenderTarget();
    bool EnsureBackbuffer(int width, int height);
    void ReleaseBackbuffer();
    bool EnsureTextFormats(float scale);
    bool PaintToBackbuffer(const StatusBannerState& state, float scale);

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    bool class_registered_ = false;
    bool visible_ = false;

    int width_ = 0;
    int height_ = 0;
    int win_x_ = 0;
    int win_y_ = 0;
    float text_scale_ = 0.0f;

    HDC mem_dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ old_bmp_ = nullptr;
    void* dib_bits_ = nullptr;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_factory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_factory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> rt_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_title_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_badge_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_detail_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_hint_;
};

}  // namespace hd2
