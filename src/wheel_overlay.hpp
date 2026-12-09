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
    std::vector<WheelItem> items;
    WheelMathResult math{};
    float max_radius_px = 128.0f;
    float scale = 1.0f;
    float opacity = 0.88f;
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
    void Render(const WheelRenderState& state);
    void Hide();

private:
    struct CachedIconBitmap {
        int width = 0;
        int height = 0;
        uint64_t hash = 0;
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool EnsureBackbuffer(int width, int height);
    void ReleaseBackbuffer();
    bool CreateRenderTargetResources();
    void DiscardRenderTargetResources();
    ID2D1Bitmap* GetOrUploadIconBitmap(const std::string& key, const BgraImage& img);
    HRESULT DrawFrame(const WheelRenderState& state);
    D2D1_COLOR_F CategoryAccent(StratagemColor c, float alpha) const;

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    bool class_registered_ = false;
    bool visible_ = false;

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
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_center_code_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_sector_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> font_badge_;

    // Cached per-RT brushes (mutated via SetColor; zero per-frame allocations)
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

    std::unordered_map<std::string, CachedIconBitmap> icon_bitmaps_;
};

}  // namespace hd2
