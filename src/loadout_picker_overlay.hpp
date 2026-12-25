#pragma once

#include "types.hpp"

#include <d2d1.h>
#include <dwrite.h>
#include <windows.h>
#include <wrl/client.h>

#include <array>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace hd2 {

struct LoadoutPickerSlotVisual {
    std::string stratagem_id;
    std::wstring short_name;
    StratagemColor color = StratagemColor::Unknown;
    const BgraImage* icon = nullptr;  // Non-owning pointer valid during Show()
};

struct LoadoutPickerPresetItem {
    std::string id;
    std::wstring name;
    std::wstring summary;
    bool is_active = false;
    int filled_count = 0;
    std::array<LoadoutPickerSlotVisual, 4> slots{};
};

struct LoadoutPickerViewState {
    UiLanguage language = UiLanguage::ZhCn;
    int selected_index = 0;
    int scroll_offset = 0;
    std::vector<LoadoutPickerPresetItem> presets;
};

struct LoadoutPickerCallbacks {
    std::function<void(int preset_index)> on_hover_index;
    std::function<void(int preset_index)> on_click_index;
    std::function<void(int delta, int visual_row_under_cursor)> on_wheel_scroll;
    std::function<void()> on_cancel;
};

// Pure-software Direct2D + DirectWrite tactical overlay for picking a Hellpod auto-equip
// loadout preset in-game without Alt-Tabbing. Uses WS_EX_NOACTIVATE (never steals game focus)
// and WDA_EXCLUDEFROMCAPTURE (invisible to screen capture).
class LoadoutPickerOverlay {
public:
    static constexpr int kMaxVisibleRows = 7;

    LoadoutPickerOverlay() = default;
    ~LoadoutPickerOverlay();

    LoadoutPickerOverlay(const LoadoutPickerOverlay&) = delete;
    LoadoutPickerOverlay& operator=(const LoadoutPickerOverlay&) = delete;

    bool Initialize(HINSTANCE hinst, LoadoutPickerCallbacks cb, std::string& err_out);
    void Shutdown();

    bool Show(HWND ref_wnd, const LoadoutPickerViewState& state);
    void Hide();
    void ClearBitmapCache();

    bool IsVisible() const { return visible_; }

    // Pure unit-testable navigation & key mapping helpers.
    static int ComputeNextIndex(int current, int delta, int count) noexcept;
    static int ClampScrollOffset(int scroll, int count, int max_visible = kMaxVisibleRows) noexcept;
    static int ComputeScrollOffset(int selected, int current_scroll, int count, int max_visible = kMaxVisibleRows) noexcept;
    static int MapNumberVkToSlot(UINT vk) noexcept;  // Returns 0..8 for '1'..'9' / VK_NUMPAD1..9, else -1

private:
    struct CachedIconBitmap {
        uint64_t sig = 0;
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bmp;
    };

    struct RowHitRect {
        int preset_index = -1;
        RECT rc{};
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool CreateRenderTarget();
    bool EnsureBackbuffer(int width, int height);
    void ReleaseBackbuffer();
    bool EnsureTextFormats(float scale);
    bool PaintToBackbuffer(const LoadoutPickerViewState& state, float scale);
    ID2D1Bitmap* GetOrCreateIconBitmap(const std::string& key, const BgraImage& img);
    static uint64_t ComputeIconSignature(const BgraImage& img);
    int HitTestRow(int x, int y) const;
    int HitTestVisualSlot(int x, int y) const;

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    bool class_registered_ = false;
    bool visible_ = false;
    LoadoutPickerCallbacks cb_{};

    int width_ = 0;
    int height_ = 0;
    int win_x_ = 0;
    int win_y_ = 0;
    float text_scale_ = 0.0f;
    int last_hover_index_ = -1;
    int pressed_index_ = -1;
    bool rmb_pressed_ = false;
    int last_mouse_x_ = -99999;
    int last_mouse_y_ = -99999;
    int wheel_accum_ = 0;
    std::vector<RowHitRect> hit_rows_;

    HDC mem_dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ old_bmp_ = nullptr;
    void* dib_bits_ = nullptr;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_factory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_factory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> rt_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_title_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_row_name_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_row_sub_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_badge_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_keycap_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_hint_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_mono_;

    std::unordered_map<std::string, CachedIconBitmap> bitmap_cache_;
};

}  // namespace hd2
