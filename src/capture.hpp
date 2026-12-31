#pragma once

#include "types.hpp"

#include <wincodec.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace hd2 {

struct CaptureFrameResult {
    bool ok = false;
    bool used_hdr = false;
    double elapsed_ms = 0.0;
    double setup_ms = 0.0;  // Included in elapsed_ms, even on WGC -> GDI fallback.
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

    // On the capture thread only. No frame is retained for a later HUD scan.
    bool PrepareHudCapture(HWND target_wnd, float width_ratio, float height_ratio);
    bool HasWgcSession() const noexcept;
    BgraImage CaptureGdiRegion(HWND target_wnd, const RectI& region);

    // Captures top-left HUD ROI (default 26% x 66%).
    // GdiSafe (HDR OFF): pure GDI BitBlt with zero D3D11/GPU contact.
    // WgcHdr  (HDR ON):  persistent single-session Win10/11 WGC FP16 HDR capture on HDR monitors
    //                    (automatically stays on GDI when Windows HDR is off, or falls back cleanly on timeout).
    CaptureFrameResult CaptureHudRoi(HWND target_wnd,
                                     float width_ratio = 0.26f,
                                     float height_ratio = 0.66f,
                                     CaptureBackend backend = CaptureBackend::GdiSafe);

    // Captures full monitor/window (used for Loadout 4-slot screen scan & Hellpod Auto-Equip).
    // When keep_buffer=true, reuses internal GDI buffers across back-to-back captures
    // (caller should invoke ReleaseGdiCache() once the multi-frame sequence finishes).
    CaptureFrameResult CaptureFullFrame(HWND target_wnd,
                                        CaptureBackend backend = CaptureBackend::GdiSafe,
                                        bool keep_buffer = false);

    bool SavePng(const BgraImage& img, const std::filesystem::path& path, std::string& err_out);
    bool LoadPng(const std::filesystem::path& path, BgraImage& out_img, std::string& err_out);

    void ReleaseCaptureSession();
    void ReleaseGdiCache();

private:
    struct WgcState;

    bool EnsureWgcForWindow(HWND target_wnd, std::string& err_out, bool* out_just_initialized = nullptr);
    bool InitWgcForMonitor(HMONITOR monitor, std::string& err_out);
    bool EnsureStaging(int w, int h, unsigned int dxgi_fmt, std::string& err_out);
    bool EnsureGdiBuffer(HDC screen_dc, int w, int h);
    void RebuildFp16Lut(float sdr_white_nits);
    float QuerySdrWhiteLevelNits(const std::wstring& gdi_device_name) const;
    static bool QueryMonitorHdrMetadata(HMONITOR monitor,
                                        RECT& out_rect,
                                        std::wstring& out_device_name,
                                        bool& out_is_hdr,
                                        std::string& err_out);
    static RECT ResolveTargetCaptureRect(HWND target_wnd, const RECT& monitor_rect);

    CaptureFrameResult CaptureRectWgc(HWND target_wnd, float w_ratio, float h_ratio, UINT timeout_ms);
    CaptureFrameResult CaptureRect(HWND target_wnd, float w_ratio, float h_ratio, CaptureBackend backend, UINT timeout_ms);
    CaptureFrameResult CaptureRectGdi(HWND target_wnd, float w_ratio, float h_ratio, const RectI* region = nullptr);

    std::unique_ptr<WgcState> wgc_;

    // Lazy-initialized 64KB FP16 scRGB -> sRGB8 LUT: allocated & computed only on first HDR WGC capture.
    float lut_built_for_nits_ = -1.0f;
    std::vector<uint8_t> fp16_to_srgb_lut_;

    HDC gdi_mem_dc_ = nullptr;
    HBITMAP gdi_dib_ = nullptr;
    HGDIOBJ gdi_old_bmp_ = nullptr;
    void* gdi_bits_ = nullptr;
    int gdi_w_ = 0;
    int gdi_h_ = 0;

    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_factory_;
};

}  // namespace hd2
