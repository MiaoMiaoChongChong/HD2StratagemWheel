#pragma once

#include "types.hpp"

#include <d3d11.h>
#include <dxgi1_6.h>
#include <wincodec.h>
#include <windows.h>
#include <wrl/client.h>

#include <array>
#include <filesystem>
#include <string>

namespace hd2 {

struct CaptureFrameResult {
    bool ok = false;
    bool used_dxgi = false;
    double elapsed_ms = 0.0;
    int full_width = 0;
    int full_height = 0;
    BgraImage image;
    std::string error;
};

class FastScreenCapturer {
public:
    FastScreenCapturer();
    ~FastScreenCapturer();

    FastScreenCapturer(const FastScreenCapturer&) = delete;
    FastScreenCapturer& operator=(const FastScreenCapturer&) = delete;

    // Captures top-left HUD ROI (default 26% x 66%).
    // Defaults to GdiSafe (zero D3D11/DXGI GPU contact); DxgiFast tries DXGI first with GDI fallback.
    CaptureFrameResult CaptureHudRoi(HWND target_wnd,
                                     float width_ratio = 0.26f,
                                     float height_ratio = 0.66f,
                                     CaptureBackend backend = CaptureBackend::GdiSafe);

    // Captures full monitor/window (used for Loadout 4-slot screen scan).
    CaptureFrameResult CaptureFullFrame(HWND target_wnd,
                                        CaptureBackend backend = CaptureBackend::GdiSafe);

    bool SavePng(const BgraImage& img, const std::filesystem::path& path, std::string& err_out);
    bool LoadPng(const std::filesystem::path& path, BgraImage& out_img, std::string& err_out);

    void ReleaseDuplication();
    void ReleaseGdiCache();

private:
    bool EnsureInitForWindow(HWND target_wnd, std::string& err_out);
    bool InitForMonitor(HMONITOR monitor, std::string& err_out);
    bool EnsureStaging(int w, int h, DXGI_FORMAT fmt, std::string& err_out);
    bool EnsureGdiBuffer(HDC screen_dc, int w, int h);
    void RebuildFp16Lut(float sdr_white_nits);
    float QuerySdrWhiteLevelNits(const std::wstring& gdi_device_name) const;

    CaptureFrameResult CaptureRectDxgi(HWND target_wnd, float w_ratio, float h_ratio, UINT timeout_ms);
    CaptureFrameResult CaptureRectGdi(HWND target_wnd, float w_ratio, float h_ratio);

    HMONITOR current_monitor_ = nullptr;
    RECT monitor_rect_{};
    float sdr_white_nits_ = 240.0f;
    float lut_built_for_nits_ = -1.0f;
    std::array<uint8_t, 65536> fp16_to_srgb_lut_{};

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_tex_;
    int staging_w_ = 0;
    int staging_h_ = 0;
    DXGI_FORMAT staging_fmt_ = DXGI_FORMAT_UNKNOWN;

    HDC gdi_mem_dc_ = nullptr;
    HBITMAP gdi_dib_ = nullptr;
    HGDIOBJ gdi_old_bmp_ = nullptr;
    void* gdi_bits_ = nullptr;
    int gdi_w_ = 0;
    int gdi_h_ = 0;

    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_factory_;
};

}  // namespace hd2
