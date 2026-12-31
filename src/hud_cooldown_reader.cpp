#include "hud_cooldown_reader.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numeric>

namespace hd2 {

namespace {

// Clean zero-bleed 12x16 tabular HUD digit templates (0-9) and 8x16 symmetric colon template,
// calibrated from native 4K WGC HDR Helldivers 2 HUD captures and verified across 720p/1080p/4K.
constexpr uint8_t kDigitRawTemplates[10][16 * 12] = {
    // Digit 0
    {0, 0, 0, 0, 51, 167, 213, 210, 197, 103, 0, 0, 0, 0, 0, 139, 252, 255, 255, 255, 255, 255, 238, 76, 0, 0, 90, 248, 255, 235, 129, 117, 184, 247, 255, 231, 0, 0, 209, 255, 241, 55, 0, 0, 0, 136, 255, 255, 0, 30, 254, 255, 182, 0, 0, 0, 0, 23, 254, 255, 0, 124, 255, 255, 146, 0, 0, 0, 0, 0, 216, 255, 0, 181, 255, 255, 114, 0, 0, 0, 0, 0, 163, 255, 0, 211, 255, 255, 96, 0, 0, 0, 0, 0, 137, 255, 0, 209, 255, 255, 99, 0, 0, 0, 0, 0, 136, 255, 0, 187, 255, 255, 112, 0, 0, 0, 0, 0, 158, 255, 0, 132, 255, 255, 147, 0, 0, 0, 0, 0, 213, 255, 0, 33, 254, 255, 184, 0, 0, 0, 0, 23, 254, 255, 0, 0, 214, 255, 240, 56, 0, 0, 0, 136, 255, 255, 0, 0, 97, 249, 255, 235, 129, 94, 165, 247, 255, 232, 0, 0, 0, 148, 254, 255, 255, 255, 255, 255, 242, 74, 0, 0, 0, 0, 55, 184, 218, 213, 198, 108, 0, 0},
    // Digit 1
    {0, 0, 0, 0, 0, 76, 83, 134, 0, 0, 0, 0, 0, 0, 0, 0, 37, 227, 255, 223, 0, 0, 0, 0, 0, 0, 42, 87, 232, 255, 255, 225, 0, 0, 0, 0, 138, 239, 249, 255, 255, 255, 255, 224, 0, 0, 0, 0, 137, 240, 246, 246, 249, 254, 255, 225, 0, 0, 0, 0, 0, 0, 0, 0, 81, 253, 255, 224, 0, 0, 0, 0, 0, 0, 0, 0, 81, 253, 255, 225, 0, 0, 0, 0, 0, 0, 0, 0, 80, 253, 255, 224, 0, 0, 0, 0, 0, 0, 0, 0, 81, 253, 255, 225, 0, 0, 0, 0, 0, 0, 0, 0, 81, 253, 255, 224, 0, 0, 0, 0, 0, 0, 0, 0, 81, 253, 255, 225, 0, 0, 0, 0, 0, 0, 0, 0, 81, 253, 255, 224, 0, 0, 0, 0, 0, 0, 0, 0, 81, 253, 255, 224, 0, 0, 0, 0, 0, 0, 0, 0, 81, 253, 255, 224, 0, 0, 0, 0, 0, 0, 0, 0, 80, 253, 255, 224, 0, 0, 0, 0, 0, 0, 0, 0, 48, 151, 162, 159, 0, 0, 0, 0},
    // Digit 2
    {0, 0, 0, 0, 34, 161, 207, 217, 207, 164, 46, 0, 0, 0, 0, 113, 244, 255, 255, 255, 255, 255, 254, 170, 0, 0, 86, 247, 255, 232, 132, 129, 161, 225, 255, 255, 0, 0, 186, 255, 245, 59, 0, 0, 0, 0, 250, 255, 0, 0, 248, 255, 203, 22, 0, 0, 0, 0, 165, 255, 0, 25, 250, 226, 159, 0, 0, 0, 0, 0, 191, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 72, 255, 255, 0, 0, 0, 0, 0, 0, 0, 0, 87, 230, 255, 251, 0, 0, 0, 0, 0, 0, 40, 167, 254, 255, 247, 109, 0, 0, 0, 0, 0, 119, 255, 255, 254, 207, 0, 0, 0, 0, 0, 27, 199, 252, 255, 225, 78, 0, 0, 0, 0, 0, 41, 227, 255, 252, 150, 21, 0, 0, 0, 0, 0, 0, 177, 255, 251, 96, 0, 0, 0, 0, 0, 0, 0, 41, 253, 255, 247, 209, 201, 201, 201, 201, 201, 201, 0, 143, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0, 143, 167, 167, 167, 168, 167, 167, 167, 167, 167, 167},
    // Digit 3
    {0, 0, 0, 0, 50, 139, 205, 213, 198, 125, 44, 0, 0, 0, 0, 154, 254, 255, 255, 255, 255, 255, 254, 138, 0, 0, 124, 252, 255, 227, 114, 73, 151, 240, 255, 254, 0, 0, 235, 255, 221, 38, 0, 0, 0, 102, 255, 255, 0, 71, 255, 255, 166, 0, 0, 0, 0, 47, 255, 255, 0, 67, 86, 86, 55, 0, 0, 0, 0, 122, 255, 255, 0, 0, 0, 0, 0, 0, 86, 102, 172, 252, 255, 227, 0, 0, 0, 0, 0, 0, 240, 255, 255, 255, 230, 82, 0, 0, 0, 0, 0, 0, 158, 170, 208, 246, 255, 247, 0, 0, 0, 0, 0, 0, 0, 0, 0, 43, 241, 255, 0, 119, 120, 119, 47, 0, 0, 0, 0, 0, 103, 255, 0, 207, 255, 255, 96, 0, 0, 0, 0, 0, 86, 255, 0, 106, 255, 255, 185, 0, 0, 0, 0, 0, 217, 255, 0, 0, 213, 255, 254, 197, 86, 67, 104, 216, 255, 255, 0, 0, 51, 227, 255, 255, 255, 255, 255, 255, 255, 193, 0, 0, 0, 0, 101, 183, 221, 223, 217, 155, 64, 0},
    // Digit 4
    {0, 0, 0, 0, 0, 0, 0, 0, 88, 118, 115, 59, 0, 0, 0, 0, 0, 0, 0, 79, 252, 255, 253, 99, 0, 0, 0, 0, 0, 0, 46, 226, 255, 255, 253, 100, 0, 0, 0, 0, 0, 0, 223, 255, 222, 255, 253, 100, 0, 0, 0, 0, 0, 183, 255, 193, 118, 255, 253, 100, 0, 0, 0, 0, 127, 254, 224, 43, 117, 255, 253, 100, 0, 0, 0, 115, 254, 255, 75, 0, 118, 255, 253, 99, 0, 0, 71, 244, 251, 99, 0, 0, 118, 255, 253, 101, 0, 33, 221, 255, 167, 0, 0, 0, 118, 255, 253, 101, 0, 241, 255, 233, 0, 0, 0, 0, 120, 255, 253, 103, 0, 250, 255, 229, 225, 225, 225, 225, 229, 255, 255, 232, 0, 244, 249, 249, 249, 249, 249, 249, 250, 255, 255, 248, 0, 0, 0, 0, 0, 0, 0, 0, 119, 255, 253, 101, 0, 0, 0, 0, 0, 0, 0, 0, 118, 255, 253, 100, 0, 0, 0, 0, 0, 0, 0, 0, 119, 255, 253, 101, 0, 0, 0, 0, 0, 0, 0, 0, 98, 200, 198, 85},
    // Digit 5
    {0, 0, 0, 100, 133, 134, 133, 133, 133, 133, 133, 82, 0, 0, 0, 215, 255, 255, 255, 255, 255, 255, 254, 173, 0, 0, 116, 243, 255, 235, 218, 218, 218, 217, 216, 179, 0, 0, 156, 250, 255, 134, 0, 0, 0, 0, 0, 0, 0, 28, 174, 253, 217, 58, 0, 0, 0, 0, 0, 0, 0, 49, 201, 255, 158, 65, 100, 157, 128, 79, 0, 0, 0, 63, 233, 251, 246, 243, 255, 255, 255, 253, 180, 73, 0, 91, 252, 254, 206, 188, 132, 166, 210, 235, 254, 176, 0, 118, 216, 208, 161, 0, 0, 0, 61, 161, 251, 224, 0, 0, 0, 0, 0, 0, 0, 0, 0, 107, 214, 253, 0, 0, 0, 0, 0, 0, 0, 0, 0, 95, 180, 255, 0, 193, 215, 124, 50, 0, 0, 0, 0, 69, 211, 255, 0, 109, 255, 169, 91, 0, 0, 0, 0, 83, 255, 255, 47, 127, 239, 253, 220, 152, 96, 102, 131, 224, 255, 255, 0, 51, 145, 231, 254, 255, 255, 255, 255, 255, 251, 149, 0, 0, 0, 75, 150, 197, 221, 224, 207, 138, 34, 0},
    // Digit 6
    {0, 0, 0, 0, 0, 88, 174, 202, 198, 151, 58, 0, 0, 0, 0, 31, 214, 255, 255, 255, 255, 255, 254, 159, 0, 0, 46, 232, 255, 251, 172, 97, 122, 223, 255, 254, 0, 0, 161, 255, 250, 86, 0, 0, 0, 37, 254, 255, 0, 0, 249, 255, 196, 0, 0, 0, 0, 0, 109, 112, 0, 113, 255, 255, 157, 0, 32, 73, 72, 37, 0, 0, 0, 189, 255, 255, 176, 199, 253, 255, 255, 253, 227, 81, 0, 222, 255, 255, 248, 254, 225, 195, 218, 252, 255, 250, 0, 225, 255, 255, 249, 108, 0, 0, 0, 105, 255, 255, 0, 206, 255, 255, 186, 0, 0, 0, 0, 0, 196, 255, 0, 159, 255, 255, 162, 0, 0, 0, 0, 0, 115, 255, 0, 66, 255, 255, 171, 0, 0, 0, 0, 0, 152, 255, 0, 0, 229, 255, 230, 43, 0, 0, 0, 35, 249, 255, 0, 0, 121, 253, 255, 231, 122, 77, 109, 222, 255, 255, 0, 0, 0, 168, 253, 255, 255, 255, 255, 255, 254, 182, 0, 0, 0, 0, 57, 169, 216, 230, 221, 173, 71, 0},
    // Digit 7
    {54, 112, 112, 112, 112, 112, 112, 112, 112, 112, 112, 112, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 246, 195, 196, 219, 218, 218, 218, 218, 218, 227, 251, 255, 226, 0, 0, 0, 0, 0, 0, 0, 29, 191, 255, 229, 21, 0, 0, 0, 0, 0, 0, 0, 167, 254, 239, 69, 0, 0, 0, 0, 0, 0, 0, 137, 255, 246, 90, 0, 0, 0, 0, 0, 0, 0, 61, 245, 247, 127, 0, 0, 0, 0, 0, 0, 0, 0, 221, 255, 213, 0, 0, 0, 0, 0, 0, 0, 0, 150, 255, 250, 67, 0, 0, 0, 0, 0, 0, 0, 51, 234, 255, 177, 0, 0, 0, 0, 0, 0, 0, 0, 126, 254, 239, 72, 0, 0, 0, 0, 0, 0, 0, 0, 218, 255, 216, 30, 0, 0, 0, 0, 0, 0, 0, 49, 255, 255, 182, 0, 0, 0, 0, 0, 0, 0, 0, 153, 255, 255, 151, 0, 0, 0, 0, 0, 0, 0, 0, 220, 255, 255, 115, 0, 0, 0, 0, 0, 0, 0, 0, 105, 112, 194, 86, 0, 0, 0, 0, 0, 0},
    // Digit 8
    {0, 0, 0, 0, 73, 190, 215, 214, 172, 109, 53, 0, 0, 0, 35, 215, 255, 255, 255, 255, 255, 255, 254, 158, 0, 0, 146, 254, 254, 217, 80, 66, 131, 230, 255, 253, 0, 0, 234, 255, 221, 36, 0, 0, 0, 76, 255, 255, 0, 0, 243, 255, 188, 0, 0, 0, 0, 0, 255, 255, 0, 0, 205, 255, 226, 36, 0, 0, 0, 100, 255, 255, 0, 0, 77, 241, 255, 213, 145, 108, 167, 253, 255, 220, 0, 0, 0, 156, 248, 255, 255, 255, 255, 255, 247, 91, 0, 0, 174, 253, 255, 225, 167, 162, 206, 237, 255, 245, 0, 111, 254, 255, 197, 0, 0, 0, 0, 54, 244, 255, 0, 230, 255, 255, 99, 0, 0, 0, 0, 0, 118, 255, 0, 239, 255, 255, 80, 0, 0, 0, 0, 0, 97, 255, 0, 163, 255, 255, 158, 0, 0, 0, 0, 0, 238, 255, 0, 0, 231, 255, 249, 147, 69, 51, 89, 201, 255, 255, 0, 0, 66, 214, 255, 255, 255, 255, 255, 255, 254, 192, 0, 0, 0, 26, 97, 197, 216, 223, 217, 162, 75, 0},
    // Digit 9
    {0, 0, 0, 0, 97, 189, 224, 231, 216, 168, 61, 0, 0, 0, 41, 221, 255, 255, 255, 255, 255, 255, 254, 139, 0, 0, 204, 255, 253, 193, 75, 63, 131, 237, 255, 251, 0, 90, 255, 255, 188, 0, 0, 0, 0, 83, 255, 255, 0, 201, 255, 255, 118, 0, 0, 0, 0, 0, 241, 255, 0, 220, 255, 255, 97, 0, 0, 0, 0, 0, 223, 255, 0, 166, 255, 255, 150, 0, 0, 0, 0, 0, 251, 255, 0, 29, 250, 255, 231, 65, 0, 0, 0, 158, 255, 255, 0, 0, 135, 253, 255, 250, 216, 202, 238, 254, 247, 255, 0, 0, 0, 112, 236, 254, 255, 255, 249, 180, 160, 255, 0, 0, 0, 0, 0, 55, 86, 76, 0, 0, 218, 255, 0, 52, 110, 110, 73, 0, 0, 0, 0, 27, 253, 255, 0, 0, 253, 255, 206, 24, 0, 0, 0, 151, 255, 255, 0, 0, 172, 255, 255, 209, 121, 120, 196, 253, 255, 193, 0, 0, 25, 197, 254, 255, 255, 255, 255, 254, 202, 28, 0, 0, 0, 0, 58, 163, 201, 200, 157, 55, 0, 0},
};

constexpr uint8_t kColonRawTemplate[16 * 8] = {
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 38, 49, 92, 92, 49, 38, 0,
    0, 128, 128, 204, 204, 128, 128, 0,
    0, 128, 128, 204, 204, 128, 128, 0,
    0, 76, 86, 152, 152, 86, 76, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 45, 57, 101, 101, 57, 45, 0,
    0, 128, 128, 204, 204, 128, 128, 0,
    0, 128, 128, 204, 204, 128, 128, 0,
    0, 62, 79, 142, 142, 79, 62, 0,
};

constexpr float kDigitWScale = 0.58f;
constexpr float kDigitHScale = 0.90f;
constexpr float kColonWScale = 0.30f;
constexpr float kColonHScale = 0.90f;
constexpr float kDigitColonOffsets[4] = {-1.167f, -0.500f, +0.500f, +1.167f};

template <size_t N>
bool NormalizeZeroMeanUnitNorm(std::array<float, N>& v) {
    double sum = 0.0;
    for (float x : v) sum += x;
    const double mean = sum / static_cast<double>(N);
    double sq = 0.0;
    for (float& x : v) {
        x = static_cast<float>(x - mean);
        sq += static_cast<double>(x) * static_cast<double>(x);
    }
    const double norm = std::sqrt(sq);
    if (norm <= 1e-5) {
        v.fill(0.0f);
        return false;
    }
    const float inv = static_cast<float>(1.0 / norm);
    for (float& x : v) x *= inv;
    return true;
}

template <size_t N>
float DotN(const std::array<float, N>& a, const std::array<float, N>& b) {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    size_t i = 0;
    for (; i + 4 <= N; i += 4) {
        s0 += a[i + 0] * b[i + 0];
        s1 += a[i + 1] * b[i + 1];
        s2 += a[i + 2] * b[i + 2];
        s3 += a[i + 3] * b[i + 3];
    }
    float s = (s0 + s1) + (s2 + s3);
    for (; i < N; ++i) s += a[i] * b[i];
    return s;
}

template <int TW, int TH>
bool SampleAndNormalizePatch(const std::vector<float>& img, int ww, int wh,
                             float x0, float y0, float bw, float bh,
                             std::array<float, static_cast<size_t>(TW * TH)>& out_p01,
                             float& out_contrast) {
    out_contrast = 0.0f;
    if (ww <= 1 || wh <= 1 || bw <= 0.5f || bh <= 0.5f) return false;
    if (x0 < 0.0f || y0 < 0.0f || x0 + bw >= static_cast<float>(ww) || y0 + bh >= static_cast<float>(wh)) {
        return false;
    }

    int ix0[TW];
    int ix1[TW];
    float wx[TW];
    const float max_x = static_cast<float>(ww - 1) - 0.001f;
    const float max_y = static_cast<float>(wh - 1) - 0.001f;
    const float sx = bw / static_cast<float>(TW);
    const float sy = bh / static_cast<float>(TH);
    for (int px = 0; px < TW; ++px) {
        const float fx = std::clamp(x0 + (static_cast<float>(px) + 0.5f) * sx - 0.5f, 0.0f, max_x);
        const int ix = static_cast<int>(fx);
        ix0[px] = ix;
        ix1[px] = (ix + 1 < ww) ? (ix + 1) : (ww - 1);
        wx[px] = fx - static_cast<float>(ix);
    }

    std::array<float, static_cast<size_t>(TW * TH)> raw{};
    const float* base = img.data();
    for (int py = 0; py < TH; ++py) {
        const float fy = std::clamp(y0 + (static_cast<float>(py) + 0.5f) * sy - 0.5f, 0.0f, max_y);
        const int iy = static_cast<int>(fy);
        const int iy1 = (iy + 1 < wh) ? (iy + 1) : (wh - 1);
        const float wy = fy - static_cast<float>(iy);
        const float omy = 1.0f - wy;
        const float* r0 = base + static_cast<size_t>(iy) * static_cast<size_t>(ww);
        const float* r1 = base + static_cast<size_t>(iy1) * static_cast<size_t>(ww);
        float* dst = raw.data() + static_cast<size_t>(py * TW);
        for (int px = 0; px < TW; ++px) {
            const float top = r0[ix0[px]] + (r0[ix1[px]] - r0[ix0[px]]) * wx[px];
            const float bot = r1[ix0[px]] + (r1[ix1[px]] - r1[ix0[px]]) * wx[px];
            dst[px] = top * omy + bot * wy;
        }
    }

    std::array<float, static_cast<size_t>(TW * TH)> tmp = raw;
    constexpr size_t kQ20 = (static_cast<size_t>(TW * TH)) / 5u;
    std::nth_element(tmp.begin(), tmp.begin() + static_cast<ptrdiff_t>(kQ20), tmp.end());
    const float bg = tmp[kQ20];

    float vmax = 0.0f;
    for (size_t i = 0; i < raw.size(); ++i) {
        const float d = std::max(0.0f, raw[i] - bg);
        out_p01[i] = d;
        if (d > vmax) vmax = d;
    }
    out_contrast = vmax;
    if (vmax < 8.0f) return false;
    const float inv = 1.0f / vmax;
    for (float& v : out_p01) v *= inv;
    return true;
}

// Three 16x16 stroke masks from the Chinese HUD status 被防空系统阻拦.
// Verify both 防空 and the final 拦 so a short activation label cannot match.
bool MatchesAirDefenseStatus(const std::vector<float>& cmin, int ww, int wh,
                             float col0_x0, float cy, float ha) {
    static const auto glyphs = [] {
        constexpr uint16_t masks[3][16] = {
            {0x0020, 0xfc70, 0xcc30, 0xcfff, 0xd8c0, 0xd8c0, 0xd0c0, 0xd8fe,
             0xd8c6, 0xccc6, 0xcc86, 0xcc86, 0xfd86, 0xfb06, 0xc704, 0xc67c},
            {0x0100, 0x0180, 0xffff, 0xc003, 0xc003, 0x4e73, 0x1c1c, 0x700e,
             0x4002, 0x3ffc, 0x7ffc, 0x0180, 0x0180, 0x0180, 0x0180, 0xffff},
            {0x2004, 0x3186, 0x30cc, 0x3018, 0xffff, 0x33fe, 0x3000, 0x3000,
             0x3c00, 0xf1fe, 0xa1fe, 0x3000, 0x3000, 0x3000, 0x3000, 0xe7ff},
        };
        std::array<std::array<float, 16 * 16>, 3> templates{};
        for (size_t i = 0; i < templates.size(); ++i) {
            for (int y = 0; y < 16; ++y) {
                for (int x = 0; x < 16; ++x) {
                    templates[i][y * 16 + x] = static_cast<float>((masks[i][y] >> (15 - x)) & 1);
                }
            }
            NormalizeZeroMeanUnitNorm(templates[i]);
        }
        return templates;
    }();

    // The text moves with the arrow grid. Allow for subpixel alignment and
    // accumulated pitch error at the far end of the seven-character label.
    constexpr float centers[] = {1.72f, 2.92f, 7.72f};
    const float side = ha * (16.0f / 15.0f);
    float total = 0.0f;
    for (size_t i = 0; i < glyphs.size(); ++i) {
        float best = 0.0f;
        const int x_steps = i == 2 ? 3 : 2;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -x_steps; dx <= x_steps; ++dx) {
                const float x = col0_x0 + (centers[i] + dx * 0.08f) * ha - side * 0.5f;
                const float y = cy + (dy * 0.08f - 0.06f) * ha - side * 0.5f;
                std::array<float, 16 * 16> patch;
                float contrast = 0.0f;
                if (SampleAndNormalizePatch<16, 16>(cmin, ww, wh, x, y, side, side, patch, contrast) &&
                    contrast >= 24.0f && NormalizeZeroMeanUnitNorm(patch)) {
                    best = std::max(best, DotN(patch, glyphs[i]));
                }
            }
        }
        if (best < 0.42f) return false;
        total += best;
    }
    return total >= 3.0f * 0.54f;
}

}  // namespace

HudCooldownReader::HudCooldownReader() {
    InitTemplates();
}

void HudCooldownReader::InitTemplates() {
    std::array<std::array<float, kDigPx>, 10> raw{};
    digit_mean_.fill(0.0f);
    for (int d = 0; d < 10; ++d) {
        for (int i = 0; i < kDigPx; ++i) {
            const float v = static_cast<float>(kDigitRawTemplates[d][i]) / 255.0f;
            raw[d][i] = v;
            digit_mean_[i] += v * 0.1f;
        }
    }
    for (int d = 0; d < 10; ++d) {
        digit_shape_tpl_[d] = raw[d];
        NormalizeZeroMeanUnitNorm(digit_shape_tpl_[d]);

        std::array<float, kDigPx> diff{};
        for (int i = 0; i < kDigPx; ++i) {
            diff[i] = raw[d][i] - digit_mean_[i];
        }
        NormalizeZeroMeanUnitNorm(diff);
        digit_ortho_tpl_[d] = diff;
    }
    for (int i = 0; i < kColPx; ++i) {
        colon_tpl_[i] = static_cast<float>(kColonRawTemplate[i]) / 255.0f;
    }
    NormalizeZeroMeanUnitNorm(colon_tpl_);
}

bool HudCooldownReader::BuildCurtainIconFeature16(const BgraImage& img,
                                                  float x0, float y0, float w, float h,
                                                  std::array<float, 16 * 16>& out_feat) {
    return HudStratagemRecognizer::BuildCurtainIconFeature16(img, x0, y0, w, h, out_feat);
}

StratagemColor HudCooldownReader::ClassifyTopBorderColor(const BgraImage& roi,
                                                         int icon_x0, int icon_y0, int icon_side) {
    if (roi.Empty() || icon_side < 16) return StratagemColor::Unknown;
    const int inset = std::clamp(icon_side / 40, 1, 3);
    // Real HD2 colored frame border is ~5% of icon_side; keeping band tight avoids sampling
    // the warm-tinted greyscale cooldown fill just beneath the top border on red-fog planets.
    const int band = std::clamp(icon_side / 16, 3, 7);
    const int x_start = std::max(0, icon_x0 + inset);
    const int x_end = std::min(roi.width, icon_x0 + icon_side - inset);
    const int y_start = std::max(0, icon_y0 + inset);
    const int y_end = std::min(roi.height, icon_y0 + inset + band);
    if (x_end <= x_start || y_end <= y_start) return StratagemColor::Unknown;

    int red_v = 0, blue_v = 0, green_v = 0, yellow_v = 0;
    int total = 0;
    const uint8_t* base = roi.bgra.data();
    const size_t stride = static_cast<size_t>(roi.width) * 4u;
    for (int y = y_start; y < y_end; ++y) {
        const uint8_t* row = base + static_cast<size_t>(y) * stride;
        for (int x = x_start; x < x_end; ++x) {
            const size_t o = static_cast<size_t>(x) * 4u;
            const int b = row[o + 0];
            const int g = row[o + 1];
            const int r = row[o + 2];
            ++total;
            if (r > 145 && r - g > 42 && r - b > 52) ++red_v;
            else if (b > 125 && b - r > 35 && g > 95) ++blue_v;
            else if (g > 125 && g - r > 20 && g - b > 20) ++green_v;
            // Require genuine golden-yellow saturation (g-b > 45 && r-b > 60) so warm crimson/sunset fog
            // bleeding through greyscale cooldown fills is never misclassified as Yellow.
            else if (r > 155 && g > 140 && r - b > 60 && g - b > 45 && std::abs(r - g) < 42) ++yellow_v;
        }
    }
    const int best = std::max({red_v, blue_v, green_v, yellow_v});
    if (best < std::max(12, total / 8)) return StratagemColor::Unknown;
    if (best == red_v) return StratagemColor::Red;
    if (best == blue_v) return StratagemColor::Blue;
    if (best == green_v) return StratagemColor::Green;
    return StratagemColor::Yellow;
}

void HudCooldownReader::MeasureRowNameAndIconState(const BgraImage& roi,
                                                   const std::vector<float>& cmin_img,
                                                   int ww, int wh,
                                                   float col0_x0, float cy_work, float ha_work,
                                                   int ds,
                                                   int icon_x0, int icon_y0, int icon_side,
                                                   float& out_name_ratio,
                                                   float& out_stat_contrast,
                                                   float& out_top_sat,
                                                   float& out_bot_sat,
                                                   float& out_icon_white_frac) {
    out_name_ratio = 1.0f;
    out_stat_contrast = 0.0f;
    out_top_sat = 0.0f;
    out_bot_sat = 0.0f;
    out_icon_white_frac = 0.0f;

    // Sample upper name text band and lower status text band in working-res cmin (suppresses blue P2 badges).
    const int x0 = std::clamp(static_cast<int>(std::floor(col0_x0)), 0, ww - 1);
    const int x1_name = std::clamp(static_cast<int>(std::ceil(col0_x0 + ha_work * 6.8f)), x0 + 1, ww);
    const int x1_stat = std::clamp(static_cast<int>(std::ceil(col0_x0 + ha_work * 9.5f)), x0 + 1, ww);

    const int ny0 = std::clamp(static_cast<int>(std::floor(cy_work - ha_work * 2.05f)), 0, wh - 1);
    const int ny1 = std::clamp(static_cast<int>(std::ceil(cy_work - ha_work * 0.85f)), ny0 + 1, wh);
    const int sy0 = std::clamp(static_cast<int>(std::floor(cy_work - ha_work * 0.55f)), 0, wh - 1);
    const int sy1 = std::clamp(static_cast<int>(std::ceil(cy_work + ha_work * 0.55f)), sy0 + 1, wh);

    std::vector<float> name_vals;
    name_vals.reserve(static_cast<size_t>((ny1 - ny0) * ((x1_name - x0 + 1) / 2)));
    for (int y = ny0; y < ny1; ++y) {
        const float* row = cmin_img.data() + static_cast<size_t>(y) * static_cast<size_t>(ww);
        for (int x = x0; x < x1_name; x += 2) name_vals.push_back(row[x]);
    }
    std::vector<float> stat_vals;
    stat_vals.reserve(static_cast<size_t>((sy1 - sy0) * ((x1_stat - x0 + 1) / 2)));
    for (int y = sy0; y < sy1; ++y) {
        const float* row = cmin_img.data() + static_cast<size_t>(y) * static_cast<size_t>(ww);
        for (int x = x0; x < x1_stat; x += 2) stat_vals.push_back(row[x]);
    }

    auto pct = [](std::vector<float>& v, float frac) -> float {
        if (v.empty()) return 0.0f;
        const size_t idx = std::min(v.size() - 1, static_cast<size_t>(static_cast<float>(v.size()) * frac));
        std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(idx), v.end());
        return v[idx];
    };

    const float bg = pct(stat_vals, 0.25f);
    const float stat_p98 = pct(stat_vals, 0.98f);
    // Use 97th percentile for name text so a stray tiny bright speck doesn't inflate dimmed names.
    const float name_p97 = pct(name_vals, 0.97f);
    out_stat_contrast = std::max(0.0f, stat_p98 - bg);
    if (out_stat_contrast >= 12.0f) {
        out_name_ratio = std::clamp((name_p97 - bg) / out_stat_contrast, 0.0f, 1.5f);
    }

    // Measure icon top-third vs bottom-third color saturation and bright-white fill (in ROI space).
    (void)ds;
    if (!roi.Empty() && icon_side >= 16) {
        const int ix0 = std::clamp(icon_x0 + icon_side / 10, 0, roi.width - 1);
        const int ix1 = std::clamp(icon_x0 + icon_side - icon_side / 10, ix0 + 1, roi.width);
        const int iy0 = std::clamp(icon_y0 + icon_side / 10, 0, roi.height - 1);
        const int iy1 = std::clamp(icon_y0 + icon_side - icon_side / 10, iy0 + 1, roi.height);
        const int ih = iy1 - iy0;
        if (ih >= 6) {
            const uint8_t* base = roi.bgra.data();
            const size_t stride = static_cast<size_t>(roi.width) * 4u;
            double top_sat_sum = 0.0, bot_sat_sum = 0.0;
            int top_n = 0, bot_n = 0, white_n = 0, total_n = 0;
            const int top_cut = iy0 + ih / 3;
            const int bot_cut = iy1 - ih / 3;
            for (int y = iy0; y < iy1; y += 2) {
                const uint8_t* row = base + static_cast<size_t>(y) * stride;
                for (int x = ix0; x < ix1; x += 2) {
                    const size_t o = static_cast<size_t>(x) * 4u;
                    const int b = row[o + 0];
                    const int g = row[o + 1];
                    const int r = row[o + 2];
                    const int mx = std::max({r, g, b});
                    const int mn = std::min({r, g, b});
                    const int sat = mx - mn;
                    const int lum = (r * 77 + g * 150 + b * 29) >> 8;
                    ++total_n;
                    if (lum >= 230) ++white_n;
                    if (y < top_cut) {
                        top_sat_sum += sat;
                        ++top_n;
                    } else if (y >= bot_cut) {
                        bot_sat_sum += sat;
                        ++bot_n;
                    }
                }
            }
            if (top_n > 0) out_top_sat = static_cast<float>(top_sat_sum / static_cast<double>(top_n));
            if (bot_n > 0) out_bot_sat = static_cast<float>(bot_sat_sum / static_cast<double>(bot_n));
            if (total_n > 0) out_icon_white_frac = static_cast<float>(white_n) / static_cast<float>(total_n);
        }
    }
}

HudCooldownReader::DigitEval HudCooldownReader::EvalDigitWithJitter(
    const std::vector<float>& cmin_img, int ww, int wh,
    float dcx, float dcy, float ha) const {
    DigitEval best{};
    float best_obj = -1e9f;

    const float bw = kDigitWScale * ha;
    const float bh = kDigitHScale * ha;

    std::array<float, kDigPx> p01{};
    std::array<float, kDigPx> ps{};
    std::array<float, kDigPx> pr{};

    float best_cx = dcx;
    float best_cy = dcy;

    auto eval_at = [&](float tx, float ty) {
        float contrast = 0.0f;
        if (!SampleAndNormalizePatch<kDigW, kDigH>(
                cmin_img, ww, wh,
                tx - bw * 0.5f, ty - bh * 0.5f, bw, bh,
                p01, contrast) ||
            contrast < 12.0f) {
            return;
        }
        ps = p01;
        if (!NormalizeZeroMeanUnitNorm(ps)) return;
        for (int i = 0; i < kDigPx; ++i) pr[i] = p01[i] - digit_mean_[i];
        if (!NormalizeZeroMeanUnitNorm(pr)) return;

        float top1_obj = -1e9f;
        float top2_obj = -1e9f;
        int top1_d = -1;
        float top1_sh = 0.0f;
        float top1_or = 0.0f;
        for (int d = 0; d < 10; ++d) {
            const float sh = DotN(ps, digit_shape_tpl_[d]);
            const float oc = DotN(pr, digit_ortho_tpl_[d]);
            const float obj = sh + 0.55f * oc;
            if (obj > top1_obj) {
                top2_obj = top1_obj;
                top1_obj = obj;
                top1_d = d;
                top1_sh = sh;
                top1_or = oc;
            } else if (obj > top2_obj) {
                top2_obj = obj;
            }
        }
        if (top1_d >= 0 && top1_obj > best_obj) {
            best_obj = top1_obj;
            best_cx = tx;
            best_cy = ty;
            best.valid = true;
            best.digit = top1_d;
            best.shape_score = top1_sh;
            best.ortho_score = top1_or;
            best.combined_margin = top1_obj - top2_obj;
            best.contrast = contrast;
        }
    };

    // Fast path: probe nominal tabular slot center first; unmistakable centered digits exit immediately!
    eval_at(dcx, dcy);
    if (best.valid && best.shape_score >= 0.91f && best.combined_margin >= 0.30f && best.contrast >= 18.0f) {
        return best;
    }

    // Coarse search absorbs +-0.095*ha (~+-1.4px at 1080p) cumulative scale/colon-center drift on M1/S2.
    const float coarse_x = std::max(0.6f, ha * 0.095f);
    const float coarse_y = std::max(0.5f, ha * 0.060f);
    const float cdx[3] = {-coarse_x, 0.0f, coarse_x};
    const float cdy[3] = {-coarse_y, 0.0f, coarse_y};
    for (float dy : cdy) {
        for (float dx : cdx) {
            if (dx == 0.0f && dy == 0.0f) continue;
            eval_at(dcx + dx, dcy + dy);
        }
    }

    // Fine refinement around coarse winner (skip when already crisp).
    if (best.valid && best.shape_score >= 0.65f &&
        !(best.shape_score >= 0.91f && best.combined_margin >= 0.30f)) {
        const float fx = std::max(0.35f, ha * 0.040f);
        const float fy = std::max(0.35f, ha * 0.035f);
        const float base_x = best_cx;
        const float base_y = best_cy;
        const float fdx[3] = {-fx, 0.0f, fx};
        const float fdy[3] = {-fy, 0.0f, fy};
        for (float dy : fdy) {
            for (float dx : fdx) {
                if (dx == 0.0f && dy == 0.0f) continue;
                eval_at(base_x + dx, base_y + dy);
            }
        }
    }
    return best;
}

HudCooldownReader::TimerReadResult HudCooldownReader::ReadTimerAtRow(
    const std::vector<float>& cmin_img, int ww, int wh,
    float col0_x0, float cy, float ha) const {
    TimerReadResult out{};
    if (ww <= 16 || wh <= 16 || ha < 6.0f) return out;

    const float x_start = std::max(1.6f * ha, col0_x0 + 2.6f * ha);
    const float x_end = std::min(static_cast<float>(ww) - 1.6f * ha, col0_x0 + 14.0f * ha);
    if (x_end <= x_start) return out;

    const float cw = kColonWScale * ha;
    const float ch = kColonHScale * ha;
    // Nyquist-safe horizontal step (~0.67px at 1080p) guarantees never stepping over the narrow colon dots.
    const float step_x = std::clamp(ha * 0.045f, 0.45f, 1.50f);
    const float dy_offsets[5] = {-0.22f * ha, -0.11f * ha, 0.0f, 0.11f * ha, 0.22f * ha};

    // Precompute O(1) per-column contrast envelope along the row strip to prune >90% flat/non-colon columns!
    const int strip_y0 = std::clamp(static_cast<int>(std::floor(cy - 0.68f * ha)), 0, wh - 1);
    const int strip_y1 = std::clamp(static_cast<int>(std::ceil(cy + 0.68f * ha)), strip_y0 + 1, wh);
    const int strip_ym = std::clamp(static_cast<int>(std::lround(cy)), strip_y0 + 1, strip_y1 - 1);
    const int ix_min = std::clamp(static_cast<int>(std::floor(x_start - cw)), 0, ww - 1);
    const int ix_max = std::clamp(static_cast<int>(std::ceil(x_end + cw)), ix_min + 1, ww);
    std::vector<uint8_t> col_active(static_cast<size_t>(ix_max - ix_min), 0);
    const float* cm_base = cmin_img.data();
    for (int ix = ix_min; ix < ix_max; ++ix) {
        float mn = 255.0f, mx_top = 0.0f, mx_bot = 0.0f;
        for (int y = strip_y0; y < strip_ym; ++y) {
            const float v = cm_base[static_cast<size_t>(y) * static_cast<size_t>(ww) + static_cast<size_t>(ix)];
            if (v < mn) mn = v;
            if (v > mx_top) mx_top = v;
        }
        for (int y = strip_ym; y < strip_y1; ++y) {
            const float v = cm_base[static_cast<size_t>(y) * static_cast<size_t>(ww) + static_cast<size_t>(ix)];
            if (v < mn) mn = v;
            if (v > mx_bot) mx_bot = v;
        }
        // A real colon column must have contrast in BOTH upper and lower halves!
        if ((mx_top - mn) >= 11.0f && (mx_bot - mn) >= 11.0f) {
            col_active[static_cast<size_t>(ix - ix_min)] = 1;
        }
    }

    struct ColonCand {
        float sc = 0.0f;
        float x = 0.0f;
        float y = 0.0f;
    };
    std::vector<ColonCand> cands;
    cands.reserve(64);

    std::array<float, kColPx> cp01{};
    for (float x = x_start; x < x_end; x += step_x) {
        const int ix = std::clamp(static_cast<int>(std::lround(x)), ix_min, ix_max - 1);
        const bool near_active =
            col_active[static_cast<size_t>(ix - ix_min)] ||
            (ix > ix_min && col_active[static_cast<size_t>(ix - 1 - ix_min)]) ||
            (ix + 1 < ix_max && col_active[static_cast<size_t>(ix + 1 - ix_min)]);
        if (!near_active) continue;

        float best_sc = -1.0f;
        float best_y = cy;
        for (float dy : dy_offsets) {
            float contrast = 0.0f;
            if (!SampleAndNormalizePatch<kColW, kColH>(
                    cmin_img, ww, wh,
                    x - cw * 0.5f, (cy + dy) - ch * 0.5f, cw, ch,
                    cp01, contrast) ||
                contrast < 12.0f) {
                continue;
            }
            if (!NormalizeZeroMeanUnitNorm(cp01)) continue;
            const float sc = DotN(cp01, colon_tpl_);
            if (sc > best_sc) {
                best_sc = sc;
                best_y = cy + dy;
            }
        }
        if (best_sc >= 0.60f) {
            cands.push_back({best_sc, x, best_y});
        }
    }
    if (cands.empty()) return out;

    std::sort(cands.begin(), cands.end(), [](const ColonCand& a, const ColonCand& b) {
        return a.sc > b.sc;
    });

    std::vector<ColonCand> peaks;
    peaks.reserve(6);
    for (const auto& c : cands) {
        bool dup = false;
        for (const auto& p : peaks) {
            if (std::fabs(c.x - p.x) < 0.40f * ha) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            peaks.push_back(c);
            if (peaks.size() >= 6) break;
        }
    }

    float best_total = -1e9f;
    const float refine_span = ha * 0.09f;
    for (const auto& pk : peaks) {
        float b_sc = pk.sc;
        float b_cx = pk.x;
        float b_cy = pk.y;
        for (int rj = -2; rj <= 2; ++rj) {
            const float ty = pk.y + (static_cast<float>(rj) * 0.5f) * refine_span;
            for (int ri = -2; ri <= 2; ++ri) {
                const float tx = pk.x + (static_cast<float>(ri) * 0.5f) * refine_span;
                float contrast = 0.0f;
                if (!SampleAndNormalizePatch<kColW, kColH>(
                        cmin_img, ww, wh,
                        tx - cw * 0.5f, ty - ch * 0.5f, cw, ch,
                        cp01, contrast) ||
                    contrast < 12.0f) {
                    continue;
                }
                if (!NormalizeZeroMeanUnitNorm(cp01)) continue;
                const float sc = DotN(cp01, colon_tpl_);
                if (sc > b_sc) {
                    b_sc = sc;
                    b_cx = tx;
                    b_cy = ty;
                }
            }
        }
        if (b_sc < 0.72f) continue;

        DigitEval digs[4]{};
        bool ok_digs = true;
        float min_sh = 1.0f;
        float min_mg = 10.0f;
        float min_ct = 255.0f;
        float sum_obj = b_sc;
        for (int i = 0; i < 4; ++i) {
            digs[i] = EvalDigitWithJitter(cmin_img, ww, wh,
                                          b_cx + kDigitColonOffsets[i] * ha, b_cy, ha);
            if (!digs[i].valid) {
                ok_digs = false;
                break;
            }
            min_sh = std::min(min_sh, digs[i].shape_score);
            min_mg = std::min(min_mg, digs[i].combined_margin);
            min_ct = std::min(min_ct, digs[i].contrast);
            sum_obj += digs[i].shape_score + 0.30f * digs[i].combined_margin;
        }
        if (!ok_digs) continue;

        const int mins = digs[0].digit * 10 + digs[1].digit;
        const int secs = digs[2].digit * 10 + digs[3].digit;
        // Strict quality & domain gate: never emit a corrupted reading (e.g. P2 nameplate occlusion).
        if (secs >= 60 || mins >= 20) continue;
        if (min_sh < 0.78f || min_mg < 0.16f || min_ct < 14.0f) continue;

        if (sum_obj > best_total) {
            best_total = sum_obj;
            out.valid = true;
            out.seconds = mins * 60 + secs;
            out.colon_score = b_sc;
            out.min_digit_score = min_sh;
            out.min_digit_margin = min_mg;
            out.colon_cx = b_cx;
            out.colon_cy = b_cy;
        }
    }
    return out;
}

HudCooldownScanResult HudCooldownReader::Analyze(
    const BgraImage& roi,
    const HudGridInfo& grid,
    const std::vector<float>& ready_row_cys,
    const std::vector<std::string>& ready_row_ids,
    const std::vector<StratagemColor>& ready_row_colors,
    const std::vector<HudCooldownCandidate>& candidates,
    const std::unordered_map<std::string, int>& known_hud_slots) const {
    HudCooldownScanResult res{};
    const auto t0 = std::chrono::steady_clock::now();
    if (roi.Empty() || !grid.valid || grid.med_side < 6.0f || grid.pitch_y < 12.0f) {
        return res;
    }

    const int ds = (grid.ds >= 2) ? 2 : 1;
    const int ww = roi.width / ds;
    const int wh = roi.height / ds;
    if (ww < 40 || wh < 40) return res;

    // Derive threshold-invariant font scale from center-to-center pitch_x (1.433x arrow height),
    // which does not shrink by 0.5px on dark backgrounds the way thresholded blob bounding boxes do!
    const float ha_work = (grid.pitch_x >= 1.25f * grid.med_side && grid.pitch_x <= 1.65f * grid.med_side)
                              ? (grid.pitch_x / 1.4333f)
                              : grid.med_side;
    const float pitch_y = grid.pitch_y;
    const float col0_x0_work = grid.col0_cx - ha_work * 0.5f;

    // 1. Enumerate non-ready candidate grid row Ys across the HUD panel vertical span.
    const float min_cy = ha_work * 2.5f;
    const float max_cy = static_cast<float>(wh) - ha_work * 1.4f;
    struct ProbedSlot {
        int slot_rel = 0;
        float cy = 0.0f;
    };
    std::vector<ProbedSlot> probe_slots;
    probe_slots.reserve(16);
    for (int k = -10; k <= 14; ++k) {
        const float cy = grid.anchor_y + static_cast<float>(k) * pitch_y;
        if (cy < min_cy || cy > max_cy) continue;
        bool is_ready = false;
        for (float rcy : ready_row_cys) {
            if (std::fabs(cy - rcy) <= pitch_y * 0.42f) {
                is_ready = true;
                break;
            }
        }
        if (!is_ready) {
            probe_slots.push_back({k, cy});
        }
    }
    if (probe_slots.empty()) {
        res.elapsed_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - t0).count();
        res.ok = true;
        return res;
    }

    // 2. Build working-res cmin buffer ONLY over the HUD text/timer bounding box (ultra-fast!).
    const int x_fill_end = std::clamp(static_cast<int>(std::ceil(col0_x0_work + ha_work * 15.0f)), 1, ww);
    const int y_fill_start = std::clamp(static_cast<int>(std::floor(probe_slots.front().cy - ha_work * 2.4f)), 0, wh - 1);
    const int y_fill_end = std::clamp(static_cast<int>(std::ceil(probe_slots.back().cy + ha_work * 1.2f)), y_fill_start + 1, wh);

    const size_t grid_n = static_cast<size_t>(ww) * static_cast<size_t>(wh);
    if (scratch_cmin_.size() != grid_n) {
        scratch_cmin_.assign(grid_n, 0.0f);
    }
    const uint8_t* roi_ptr = roi.bgra.data();
    const size_t roi_stride = static_cast<size_t>(roi.width) * 4u;
    for (int y = y_fill_start; y < y_fill_end; ++y) {
        float* cm_row = scratch_cmin_.data() + static_cast<size_t>(y) * static_cast<size_t>(ww);
        if (ds == 2) {
            const uint8_t* s0 = roi_ptr + static_cast<size_t>(y * 2) * roi_stride;
            const uint8_t* s1 = s0 + roi_stride;
            for (int x = 0; x < x_fill_end; ++x) {
                const size_t o = static_cast<size_t>(x * 2) * 4u;
                const float b = 0.25f * static_cast<float>(s0[o + 0] + s0[o + 4] + s1[o + 0] + s1[o + 4]);
                const float g = 0.25f * static_cast<float>(s0[o + 1] + s0[o + 5] + s1[o + 1] + s1[o + 5]);
                const float r = 0.25f * static_cast<float>(s0[o + 2] + s0[o + 6] + s1[o + 2] + s1[o + 6]);
                cm_row[x] = std::min(r, std::min(g, b));
            }
        } else {
            const uint8_t* s0 = roi_ptr + static_cast<size_t>(y) * roi_stride;
            for (int x = 0; x < x_fill_end; ++x) {
                const size_t o = static_cast<size_t>(x) * 4u;
                const float b = static_cast<float>(s0[o + 0]);
                const float g = static_cast<float>(s0[o + 1]);
                const float r = static_cast<float>(s0[o + 2]);
                cm_row[x] = std::min(r, std::min(g, b));
            }
        }
    }

    // 3. Probe every non-ready grid slot for timer, row state, border color, and curtain-invariant icon features.
    const float ha_roi = ha_work * static_cast<float>(ds);
    const float first_arrow_x0_roi = col0_x0_work * static_cast<float>(ds);
    const int icon_side = std::max(24, static_cast<int>(std::lround(ha_roi * 2.82f)));
    const int icon_x1 = static_cast<int>(std::lround(first_arrow_x0_roi - ha_roi * 1.62f));
    const int icon_x0 = icon_x1 - icon_side;

    // Precompute shifted/scaled icon features per observed row so matching against N candidates is O(N) dot products!
    struct RowShiftFeats {
        int count = 0;
        std::array<std::array<float, 16 * 16>, 9> feats{};
    };
    std::vector<RowShiftFeats> row_shift_feats;

    for (const auto& ps : probe_slots) {
        const float arrow_y1_roi = (ps.cy + ha_work * 0.5f) * static_cast<float>(ds);
        const int icon_y1 = static_cast<int>(std::lround(arrow_y1_roi + ha_roi * 0.14f));
        const int icon_y0 = icon_y1 - icon_side;

        float name_ratio = 1.0f;
        float stat_contrast = 0.0f;
        float top_sat = 0.0f;
        float bot_sat = 0.0f;
        float icon_white_frac = 0.0f;
        MeasureRowNameAndIconState(roi, scratch_cmin_, ww, wh,
                                   col0_x0_work, ps.cy, ha_work, ds,
                                   icon_x0, icon_y0, icon_side,
                                   name_ratio, stat_contrast, top_sat, bot_sat, icon_white_frac);

        // Quick prune empty rows outside the HUD panel (no bright status text at all).
        if (stat_contrast < 16.0f) continue;

        const TimerReadResult tr = ReadTimerAtRow(scratch_cmin_, ww, wh, col0_x0_work, ps.cy, ha_work);

        HudRowTimerKind kind = HudRowTimerKind::None;
        if (tr.valid) {
            // Distinguish true Cooldown vs Inbound/Active (cross-language!):
            // - Under WGC HDR (and native SDR): Cooldown dims the stratagem name line (~0.49..0.78 ratio)
            //   and restores color top-to-bottom (top_sat >= bot_sat); Inbound/Active keeps name full white
            //   (~0.95..1.00 ratio) and timer is short (<= 35s).
            // - Under legacy clipped GDI on short timers (<= 20s): Inbound icons clip >75% solid white
            //   even though remaining time is tiny (e.g. 00:03).
            const bool name_clearly_dimmed = (name_ratio <= 0.82f);
            const bool name_clearly_bright = (name_ratio >= 0.88f);
            if (name_clearly_dimmed) {
                kind = HudRowTimerKind::Cooldown;
            } else if (tr.seconds <= 35 && name_clearly_bright) {
                if (icon_white_frac >= 0.55f || bot_sat > top_sat + 6.0f || tr.seconds <= 12) {
                    kind = HudRowTimerKind::InboundOrActive;
                } else {
                    kind = HudRowTimerKind::Cooldown;
                }
            } else if (tr.seconds > 35) {
                kind = HudRowTimerKind::Cooldown;
            } else {
                kind = (top_sat >= bot_sat + 4.0f) ? HudRowTimerKind::Cooldown : HudRowTimerKind::InboundOrActive;
            }
        } else if (stat_contrast >= 32.0f &&
                   MatchesAirDefenseStatus(scratch_cmin_, ww, wh, col0_x0_work, ps.cy, ha_work)) {
            kind = HudRowTimerKind::AirDefenseBlocked;
        } else {
            // No MM:SS timer detected on this non-ready row:
            // - Dimmed name + desaturated icon => Depleted (e.g. 0/3 Orbital Laser / 不可用)
            // - Bright name + strongly colored icon => Activating / ball in hand (e.g. 正在启动)
            if (stat_contrast >= 32.0f && name_ratio <= 0.72f && top_sat < 22.0f && bot_sat < 22.0f) {
                kind = HudRowTimerKind::Depleted;
            } else if (stat_contrast >= 35.0f && name_ratio >= 0.90f &&
                       (top_sat >= 28.0f || bot_sat >= 28.0f)) {
                kind = HudRowTimerKind::InboundOrActive;
            } else {
                continue;
            }
        }

        HudCooldownObservation obs{};
        obs.row_cy_work = ps.cy;
        obs.grid_slot_rel = ps.slot_rel;
        obs.kind = kind;
        obs.seconds_remaining = tr.valid ? tr.seconds : -1;
        obs.colon_score = tr.colon_score;
        obs.min_digit_score = tr.min_digit_score;
        obs.min_digit_margin = tr.min_digit_margin;
        obs.name_brightness_ratio = name_ratio;

        RowShiftFeats rsf{};
        if (!candidates.empty() &&
            icon_x0 >= 0 && icon_y0 >= 0 && icon_x1 <= roi.width && icon_y1 <= roi.height) {
            obs.top_border_color = ClassifyTopBorderColor(roi, icon_x0, icon_y0, icon_side);
            obs.has_icon_feat = BuildCurtainIconFeature16(
                roi,
                static_cast<float>(icon_x0), static_cast<float>(icon_y0),
                static_cast<float>(icon_side), static_cast<float>(icon_side),
                obs.icon_feat16);

            // A blocked aircraft shows its full, unwiped icon. Sample the original
            // floating-point grid, as rounding to a timer crop loses the thin wing markings.
            const bool aa = kind == HudRowTimerKind::AirDefenseBlocked;
            const float fside = static_cast<float>(icon_side);
            const float s = aa ? ha_roi * 2.88f : fside * 0.97f;
            const float icx = aa ? first_arrow_x0_roi - ha_roi * 2.97f : icon_x0 + fside * 0.5f;
            const float icy = aa ? ps.cy * ds - ha_roi * 0.79f : icon_y0 + fside * 0.5f;
            const float shift = (aa ? 0.02f : 0.06f) * fside;
            const float shifts[3] = {-shift, 0.0f, shift};
            for (float dy : shifts) {
                for (float dx : shifts) {
                    if (rsf.count < static_cast<int>(rsf.feats.size()) &&
                        BuildCurtainIconFeature16(roi, icx + dx - s * 0.5f, icy + dy - s * 0.5f,
                                                  s, s, rsf.feats[static_cast<size_t>(rsf.count)])) {
                        ++rsf.count;
                    }
                }
            }
        }

        res.rows.push_back(std::move(obs));
        row_shift_feats.push_back(std::move(rsf));
    }

    // 4. Optimal 1-to-1 matching between observed non-ready rows and candidate stratagems.
    // Combine ready-row rigid anchors (relative integer slot offsets) + curtain-invariant icon similarity + color guard.
    if (!res.rows.empty() && !candidates.empty()) {
        struct ReadyAnchor {
            int row_slot = 0;
            int known_slot = 0;
            bool is_yellow = false;
        };
        std::vector<ReadyAnchor> anchors;
        const size_t n_ready = std::min({ready_row_cys.size(), ready_row_ids.size(), ready_row_colors.size()});
        for (size_t i = 0; i < n_ready; ++i) {
            const auto it = known_hud_slots.find(ready_row_ids[i]);
            if (it == known_hud_slots.end()) continue;
            const int rslot = static_cast<int>(std::lround((ready_row_cys[i] - grid.anchor_y) / pitch_y));
            const bool is_y = (ready_row_colors[i] == StratagemColor::Yellow);
            anchors.push_back({rslot, it->second, is_y});
        }

        // Compute consensus anchor delta (row_slot - known_slot) for non-yellow carried block.
        bool has_carried_delta = false;
        int carried_delta = 0;
        {
            std::vector<int> deltas;
            for (const auto& a : anchors) {
                if (!a.is_yellow) deltas.push_back(a.row_slot - a.known_slot);
            }
            if (!deltas.empty()) {
                std::sort(deltas.begin(), deltas.end());
                carried_delta = deltas[deltas.size() / 2];
                has_carried_delta = true;
            }
        }

        const size_t R = res.rows.size();
        const size_t C = candidates.size();
        std::vector<std::vector<float>> total_scores(R, std::vector<float>(C, -10.0f));
        std::vector<std::vector<float>> icon_scores(R, std::vector<float>(C, -1.0f));
        std::vector<std::vector<bool>> rigidly_anchored(R, std::vector<bool>(C, false));

        for (size_t ri = 0; ri < R; ++ri) {
            const auto& row = res.rows[ri];
            const auto& rsf = row_shift_feats[ri];
            const bool blocked_by_aa = row.kind == HudRowTimerKind::AirDefenseBlocked;
            for (size_t ci = 0; ci < C; ++ci) {
                const auto& cand = candidates[ci];
                if (cand.air_defense_only && !blocked_by_aa) continue;
                if (blocked_by_aa && !IsAirSupportStratagem(cand.stratagem_id, cand.color)) continue;

                // Hard color guard: if top icon border color is clearly visible and contradicts candidate color, reject.
                if (row.top_border_color != StratagemColor::Unknown &&
                    cand.color != StratagemColor::Unknown &&
                    row.top_border_color != cand.color) {
                    continue;
                }

                // Compute best shift/scale-tolerant curtain-invariant 16x16 icon similarity.
                float best_isim = -1.0f;
                if (rsf.count > 0 && cand.feat_count > 0) {
                    for (int rf = 0; rf < rsf.count; ++rf) {
                        for (int cf = 0; cf < cand.feat_count; ++cf) {
                            const float sc = DotN(rsf.feats[static_cast<size_t>(rf)],
                                                  cand.feats[static_cast<size_t>(cf)]);
                            if (sc > best_isim) best_isim = sc;
                        }
                    }
                }
                icon_scores[ri][ci] = best_isim;

                // A previous slot is insufficient evidence for an AA block. This also
                // handles dashed free-mission icons whose border color is unknown.
                if (blocked_by_aa) {
                    if (best_isim >= 0.72f) total_scores[ri][ci] = best_isim;
                    continue;
                }

                // Preloaded-only (unpinned) candidates MUST pass strict icon verification & be an actual timer row
                // (never hallucinate a ghost sector if player manually swapped loadout without F8/F9!).
                if (cand.is_preloaded_only) {
                    if (row.kind != HudRowTimerKind::Cooldown && row.kind != HudRowTimerKind::InboundOrActive) {
                        continue;
                    }
                    if (best_isim < 0.45f) continue;
                    total_scores[ri][ci] = best_isim;
                    continue;
                }

                float pos_bonus = 0.0f;
                bool anchored_hit = false;
                if (cand.has_last_hud_slot && cand.color != StratagemColor::Yellow && has_carried_delta) {
                    const int expected_slot = cand.last_hud_slot + carried_delta;
                    const int diff = std::abs(row.grid_slot_rel - expected_slot);
                    if (diff == 0) {
                        pos_bonus += 0.34f;
                        anchored_hit = true;
                    } else if (diff == 1) {
                        pos_bonus += 0.06f;
                    } else {
                        pos_bonus -= 0.12f;
                    }
                    // Enforce strict monotonic relative order against every non-yellow ready anchor.
                    for (const auto& a : anchors) {
                        if (a.is_yellow) continue;
                        if ((cand.last_hud_slot < a.known_slot && row.grid_slot_rel >= a.row_slot) ||
                            (cand.last_hud_slot > a.known_slot && row.grid_slot_rel <= a.row_slot)) {
                            pos_bonus -= 0.40f;
                            anchored_hit = false;
                            break;
                        }
                    }
                } else if (cand.stratagem_id == "resupply") {
                    // Resupply always sits in the top yellow section (slot <= 1 relative to first row, or above carried anchors).
                    bool below_carried = false;
                    for (const auto& a : anchors) {
                        if (!a.is_yellow && row.grid_slot_rel >= a.row_slot) {
                            below_carried = true;
                            break;
                        }
                    }
                    if (below_carried) {
                        pos_bonus -= 0.50f;
                    } else if (row.top_border_color == StratagemColor::Yellow) {
                        pos_bonus += 0.10f;
                    }
                }

                // Small color-match confirmation bonus when border color agrees.
                if (row.top_border_color != StratagemColor::Unknown &&
                    row.top_border_color == cand.color) {
                    pos_bonus += 0.06f;
                }

                const float eff_isim = (best_isim > 0.0f) ? best_isim : 0.0f;
                const float tot = eff_isim + pos_bonus;
                // Require either strong icon match (>=0.40) OR rigid anchor + plausible icon/no-icon fallback.
                const bool accept = (best_isim >= 0.40f && tot >= 0.40f) ||
                                    (anchored_hit && (cand.feat_count == 0 || best_isim >= 0.16f) && tot >= 0.44f);
                if (accept) {
                    total_scores[ri][ci] = tot;
                    rigidly_anchored[ri][ci] = anchored_hit;
                }
            }
        }

        // Greedy 1-to-1 assignment by highest score, enforcing row-level ambiguity margin.
        struct PairCand {
            size_t ri = 0;
            size_t ci = 0;
            float tot = -10.0f;
            float isim = -1.0f;
            bool anchored = false;
        };
        std::vector<PairCand> pairs;
        pairs.reserve(R * C);
        for (size_t ri = 0; ri < R; ++ri) {
            for (size_t ci = 0; ci < C; ++ci) {
                if (total_scores[ri][ci] > 0.0f) {
                    pairs.push_back({ri, ci, total_scores[ri][ci], icon_scores[ri][ci], rigidly_anchored[ri][ci]});
                }
            }
        }
        std::sort(pairs.begin(), pairs.end(), [](const PairCand& a, const PairCand& b) {
            return a.tot > b.tot;
        });

        std::vector<bool> row_used(R, false);
        std::vector<bool> cand_used(C, false);
        for (const auto& p : pairs) {
            if (row_used[p.ri] || cand_used[p.ci]) continue;
            const auto& cand = candidates[p.ci];
            const bool blocked_by_aa = res.rows[p.ri].kind == HudRowTimerKind::AirDefenseBlocked;

            // Compute margin over best remaining competing candidate for the same row.
            float second_tot = -10.0f;
            float second_isim = -1.0f;
            for (size_t cj = 0; cj < C; ++cj) {
                if (cj == p.ci || (!blocked_by_aa && cand_used[cj])) continue;
                if (total_scores[p.ri][cj] > second_tot) second_tot = total_scores[p.ri][cj];
                if (icon_scores[p.ri][cj] > second_isim) second_isim = icon_scores[p.ri][cj];
            }
            const float margin = (second_tot > -5.0f) ? (p.tot - second_tot) : 1.0f;
            const float imargin = (second_isim > -0.5f) ? (p.isim - second_isim) : 1.0f;

            if (cand.is_preloaded_only || blocked_by_aa) {
                if (imargin < 0.10f) continue;
            } else if (!p.anchored && margin < 0.06f) {
                // Ambiguous unanchored row (e.g. identical 120mm vs 380mm icons without anchor): skip safely!
                continue;
            }

            row_used[p.ri] = true;
            cand_used[p.ci] = true;
            auto& row = res.rows[p.ri];
            row.matched_stratagem_id = cand.stratagem_id;
            row.icon_match_score = p.isim;
            row.assign_score = p.tot;
            row.matched_from_preload = cand.is_preloaded_only;

            // A support drop can start at 00:14 with a fully colored icon, before
            // the inbound wipe is visible. Require a matched long-cooldown blue item.
            if (row.kind == HudRowTimerKind::Cooldown && row.seconds_remaining <= 15 &&
                row.name_brightness_ratio >= 0.95f && cand.color == StratagemColor::Blue &&
                cand.base_cooldown_sec > 35) {
                row.kind = HudRowTimerKind::InboundOrActive;
            }
        }
    }

    res.elapsed_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t0).count();
    res.ok = true;
    return res;
}

// ============================================================================
// StratagemCooldownTracker
// ============================================================================

void StratagemCooldownTracker::Clear() {
    entries_.clear();
    known_hud_slots_.clear();
    has_slot_anchor_ = false;
}

void StratagemCooldownTracker::OnStratagemCalled(const std::string& stratagem_id, uint64_t now_ms) {
    if (stratagem_id.empty() || stratagem_id == "reinforce") return;
    auto& e = entries_[stratagem_id];
    e.called_tick_ms = now_ms;
    if (e.kind == CooldownStateKind::Ready) {
        e.kind = CooldownStateKind::CalledPending;
    }
}

void StratagemCooldownTracker::OnHudReadyItems(const std::vector<WheelItem>& live_items,
                                               const std::vector<float>& row_cys,
                                               const HudGridInfo& grid,
                                               const std::vector<WheelItem>& pinned_items,
                                               const StratagemDatabase& db,
                                               uint64_t now_ms) {
    // 1. Update relative HUD row slot map from currently ready rows (keeping coordinate frame anchored
    //    to any previously known non-yellow carried stratagem so dynamic yellow insertions don't drift slots).
    if (grid.valid && grid.pitch_y >= 12.0f && live_items.size() == row_cys.size() && !live_items.empty()) {
        int frame_offset = 0;
        bool anchored = false;
        if (has_slot_anchor_) {
            std::vector<int> offsets;
            for (size_t i = 0; i < live_items.size(); ++i) {
                const auto& it = live_items[i];
                if (!it.db_verified || it.color == StratagemColor::Yellow || it.stratagem_id.empty()) continue;
                const auto kit = known_hud_slots_.find(it.stratagem_id);
                if (kit != known_hud_slots_.end()) {
                    const int cur_rel = static_cast<int>(std::lround((row_cys[i] - grid.anchor_y) / grid.pitch_y));
                    offsets.push_back(kit->second - cur_rel);
                }
            }
            if (!offsets.empty()) {
                std::sort(offsets.begin(), offsets.end());
                frame_offset = offsets[offsets.size() / 2];
                anchored = true;
            }
        }
        if (!has_slot_anchor_ || anchored) {
            for (size_t i = 0; i < live_items.size(); ++i) {
                const auto& it = live_items[i];
                if (!it.db_verified || it.stratagem_id.empty()) continue;
                const int cur_rel = static_cast<int>(std::lround((row_cys[i] - grid.anchor_y) / grid.pitch_y));
                known_hud_slots_[it.stratagem_id] = cur_rel + frame_offset;
                if (it.color != StratagemColor::Yellow) has_slot_anchor_ = true;
            }
        }
    }

    // 2. Any stratagem visible with ready arrows immediately resets to Ready (calibrated to 0!).
    for (const auto& it : live_items) {
        if (it.stratagem_id.empty() || it.unknown_new) continue;
        // Record even the first ready observation. An older phase-2 reply must
        // never re-lock a newly available aircraft or restore an old rearm timer.
        auto& e = entries_[it.stratagem_id];
        e.kind = CooldownStateKind::Ready;
        e.last_calibrated_tick_ms = now_ms;
        e.end_tick_ms = 0;
        e.total_sec = 0;
        e.pending_jump_sec = -1;
        e.pending_jump_tick_ms = 0;
    }

    // 3. For pinned stratagems now marked on_cooldown that have no active calibrated/inbound/depleted entry yet,
    //    seed a fallback CooldownEstimated entry using stratagems.json cooldown (Phase 2 will overwrite ~1ms later
    //    whenever HUD digits are readable!).
    for (const auto& p : pinned_items) {
        if (!IsWheelItemBlockedByCooldown(p) || p.stratagem_id.empty()) continue;
        auto& e = entries_[p.stratagem_id];
        if (e.kind == CooldownStateKind::CooldownCalibrated ||
            e.kind == CooldownStateKind::InboundOrActive ||
            e.kind == CooldownStateKind::Depleted ||
            e.kind == CooldownStateKind::AirDefenseBlocked) {
            continue;
        }
        if (e.kind == CooldownStateKind::CooldownEstimated && e.end_tick_ms > now_ms) {
            continue;
        }
        int base_cd = 0;
        if (const auto* dbe = db.FindById(p.stratagem_id)) {
            base_cd = ParseCooldownSeconds(dbe->cooldown);
        }
        if (base_cd > 0) {
            // If user called this stratagem via tool recently (< 25s), anchor fallback start near call time.
            const uint64_t start_ms =
                (e.called_tick_ms > 0 && now_ms >= e.called_tick_ms && (now_ms - e.called_tick_ms) <= 25000ULL)
                    ? e.called_tick_ms
                    : now_ms;
            e.kind = CooldownStateKind::CooldownEstimated;
            e.total_sec = base_cd;
            e.end_tick_ms = start_ms + static_cast<uint64_t>(base_cd) * 1000ULL;
        }
    }
}

std::vector<std::string> StratagemCooldownTracker::OnHudCooldownObservations(
    const std::vector<HudCooldownObservation>& observations,
    const StratagemDatabase& db,
    uint64_t capture_tick_ms,
    uint64_t now_ms) {
    std::vector<std::string> promoted_preloads;
    const uint64_t ref_tick = (capture_tick_ms > 0 && capture_tick_ms <= now_ms) ? capture_tick_ms : now_ms;

    for (const auto& obs : observations) {
        if (obs.matched_stratagem_id.empty() || obs.matched_stratagem_id == "reinforce") continue;
        const std::string& id = obs.matched_stratagem_id;
        const auto* dbe = db.FindById(id);
        if (obs.kind == HudRowTimerKind::AirDefenseBlocked &&
            (!dbe || !IsAirSupportStratagem(id, dbe->color))) continue;
        auto& e = entries_[id];
        if (ref_tick < e.last_calibrated_tick_ms) continue;

        if (obs.kind == HudRowTimerKind::AirDefenseBlocked) {
            e = {};
            e.kind = CooldownStateKind::AirDefenseBlocked;
            e.last_calibrated_tick_ms = ref_tick;
        } else if (obs.kind == HudRowTimerKind::Cooldown && obs.seconds_remaining >= 0) {
            const int base_cd = dbe ? ParseCooldownSeconds(dbe->cooldown) : 0;
            const int obs_sec = obs.seconds_remaining;
            const bool very_crisp = (obs.min_digit_score >= 0.85f && obs.min_digit_margin >= 0.22f);

            // Monotonic anti-glitch guard against partial occlusion (e.g. teammate nameplate P2):
            // If we already have a fresh calibrated clock and the new reading deviates by > 6s,
            // require either a razor-sharp reading or 2 consistent scans before jumping!
            bool accept_update = true;
            if (e.kind == CooldownStateKind::CooldownCalibrated &&
                e.last_calibrated_tick_ms > 0 &&
                ref_tick >= e.last_calibrated_tick_ms &&
                (ref_tick - e.last_calibrated_tick_ms) <= 120000ULL) {
                const int expected_rem = (e.end_tick_ms > ref_tick)
                                             ? static_cast<int>((e.end_tick_ms - ref_tick + 500ULL) / 1000ULL)
                                             : 0;
                const int diff = std::abs(obs_sec - expected_rem);
                if (diff > 6 && !very_crisp) {
                    const bool matches_pending =
                        (e.pending_jump_sec >= 0 &&
                         ref_tick >= e.pending_jump_tick_ms &&
                         (ref_tick - e.pending_jump_tick_ms) <= 8000ULL &&
                         std::abs(obs_sec -
                                  std::max(0, e.pending_jump_sec -
                                                  static_cast<int>((ref_tick - e.pending_jump_tick_ms) / 1000ULL))) <= 3);
                    if (!matches_pending) {
                        e.pending_jump_sec = obs_sec;
                        e.pending_jump_tick_ms = ref_tick;
                        accept_update = false;
                    }
                }
            }

            if (accept_update) {
                const bool was_inbound = (e.kind == CooldownStateKind::InboundOrActive);
                const bool was_fresh_cd = (e.kind != CooldownStateKind::CooldownCalibrated);
                e.kind = CooldownStateKind::CooldownCalibrated;
                e.end_tick_ms = ref_tick + static_cast<uint64_t>(obs_sec) * 1000ULL;
                e.last_calibrated_tick_ms = ref_tick;
                e.pending_jump_sec = -1;
                e.pending_jump_tick_ms = 0;

                // Adapt total_sec smoothly:
                // - If transitioning right out of InboundOrActive:
                //   * obs_sec >= 15 => reflects true upgraded/modified total (e.g. 153s or 120s Eagle Rearm).
                //   * obs_sec < 15 with short base_cd <= 20 => short Eagle single-charge cooldown (reset from any prior 120s Rearm!).
                // - If obs_sec exceeds base_cd (e.g. Orbital Fluctuations +25% or Eagle Rearm 120s vs 15s charge CD),
                //   raise total_sec immediately so progress arc never overflows.
                if (was_inbound && obs_sec >= 15) {
                    e.total_sec = obs_sec;
                } else if (was_fresh_cd && base_cd > 0 && base_cd <= 20 && obs_sec <= 20) {
                    e.total_sec = std::max(obs_sec, base_cd);
                } else if (was_fresh_cd || e.total_sec <= 0) {
                    e.total_sec = std::max(obs_sec, base_cd);
                } else if (obs_sec > e.total_sec) {
                    e.total_sec = obs_sec;
                }
                if (e.total_sec <= 0) e.total_sec = std::max(obs_sec, 1);
            }
        } else if (obs.kind == HudRowTimerKind::InboundOrActive) {
            // Never overwrite an active long calibrated cooldown (>35s remaining) with an Inbound guess
            // unless we actually read a crisp short inbound timer (<=15s) or no calibrated cooldown exists.
            const bool has_active_long_cd =
                (e.kind == CooldownStateKind::CooldownCalibrated &&
                 e.end_tick_ms > ref_tick + 35000ULL);
            if (!has_active_long_cd) {
                e.kind = CooldownStateKind::InboundOrActive;
                e.last_calibrated_tick_ms = ref_tick;
                if (obs.seconds_remaining >= 0) {
                    e.end_tick_ms = ref_tick + static_cast<uint64_t>(obs.seconds_remaining) * 1000ULL;
                    e.total_sec = std::max(e.total_sec, std::max(obs.seconds_remaining, 1));
                } else {
                    e.end_tick_ms = 0;
                }
            }
        } else if (obs.kind == HudRowTimerKind::Depleted) {
            const bool just_called = (e.called_tick_ms > 0 && ref_tick >= e.called_tick_ms &&
                                      (ref_tick - e.called_tick_ms) < 5000ULL);
            if (!just_called) {
                e.kind = CooldownStateKind::Depleted;
                e.end_tick_ms = 0;
                e.last_calibrated_tick_ms = ref_tick;
            }
        }

        if (obs.matched_from_preload) {
            promoted_preloads.push_back(id);
        }
    }
    return promoted_preloads;
}

bool StratagemCooldownTracker::ApplyToWheelItems(std::vector<WheelItem>& items,
                                                 const StratagemDatabase& db,
                                                 uint64_t now_ms) const {
    bool any_ticking = false;
    for (auto& it : items) {
        it.cooldown_kind = CooldownStateKind::Ready;
        it.cooldown_remaining_sec = -1;
        it.cooldown_total_sec = 0;
        it.cooldown_progress = 0.0f;

        if (!IsWheelItemBlockedByCooldown(it) || it.stratagem_id.empty()) {
            continue;
        }
        const auto eit = entries_.find(it.stratagem_id);
        if (eit == entries_.end()) {
            continue;
        }
        const auto& e = eit->second;
        if (e.kind == CooldownStateKind::CooldownCalibrated ||
            e.kind == CooldownStateKind::CooldownEstimated) {
            const int rem = (e.end_tick_ms > now_ms)
                                ? static_cast<int>((e.end_tick_ms - now_ms + 999ULL) / 1000ULL)
                                : 0;
            int tot = e.total_sec;
            if (tot <= 0) {
                if (const auto* dbe = db.FindById(it.stratagem_id)) {
                    tot = ParseCooldownSeconds(dbe->cooldown);
                }
            }
            tot = std::max(tot, std::max(rem, 1));
            it.cooldown_kind = e.kind;
            it.cooldown_remaining_sec = rem;
            it.cooldown_total_sec = tot;
            it.cooldown_progress = std::clamp(static_cast<float>(rem) / static_cast<float>(tot), 0.0f, 1.0f);
            if (rem > 0) any_ticking = true;
        } else if (e.kind == CooldownStateKind::InboundOrActive) {
            it.cooldown_kind = CooldownStateKind::InboundOrActive;
            if (e.end_tick_ms > now_ms) {
                const int rem = static_cast<int>((e.end_tick_ms - now_ms + 999ULL) / 1000ULL);
                it.cooldown_remaining_sec = rem;
                it.cooldown_total_sec = std::max(e.total_sec, std::max(rem, 1));
                it.cooldown_progress = std::clamp(
                    static_cast<float>(rem) / static_cast<float>(it.cooldown_total_sec), 0.0f, 1.0f);
                any_ticking = true;
            } else {
                it.cooldown_remaining_sec = -1;
                it.cooldown_progress = 1.0f;
            }
        } else if (e.kind == CooldownStateKind::Depleted || e.kind == CooldownStateKind::AirDefenseBlocked) {
            it.cooldown_kind = e.kind;
        }
    }
    return any_ticking;
}

const StratagemCooldownTracker::Entry* StratagemCooldownTracker::FindEntry(const std::string& stratagem_id) const {
    const auto it = entries_.find(stratagem_id);
    return (it != entries_.end()) ? &it->second : nullptr;
}

bool StratagemCooldownTracker::HasFreshAirDefenseBlock(const std::string& stratagem_id, uint64_t now_ms) const {
    // Direct hotkeys do not open the HUD for a new scan. Only act on recent evidence.
    const auto* entry = FindEntry(stratagem_id);
    return entry && entry->kind == CooldownStateKind::AirDefenseBlocked &&
           now_ms >= entry->last_calibrated_tick_ms && now_ms - entry->last_calibrated_tick_ms <= 2000ULL;
}

}  // namespace hd2
