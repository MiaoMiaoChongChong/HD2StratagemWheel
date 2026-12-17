#include "wiki_icon_fetcher.hpp"

#include "capture.hpp"

#include <d2d1_3.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <nlohmann/json.hpp>
#include <objbase.h>
#include <wincodec.h>
#include <winhttp.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace hd2 {

using Microsoft::WRL::ComPtr;

namespace {

struct WinHttpHandle {
    HINTERNET h = nullptr;

    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET handle) : h(handle) {}
    ~WinHttpHandle() { Reset(); }

    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;

    WinHttpHandle(WinHttpHandle&& other) noexcept : h(other.h) {
        other.h = nullptr;
    }
    WinHttpHandle& operator=(WinHttpHandle&& other) noexcept {
        if (this != &other) {
            Reset();
            h = other.h;
            other.h = nullptr;
        }
        return *this;
    }

    void Reset(HINTERNET new_h = nullptr) {
        if (h) WinHttpCloseHandle(h);
        h = new_h;
    }
};

std::string StripFilePrefix(std::string_view raw) {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\r' || raw.front() == '\n')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n')) {
        raw.remove_suffix(1);
    }
    if (raw.size() >= 5) {
        std::string pfx(raw.substr(0, 5));
        for (char& c : pfx) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (pfx == "file:") {
            raw.remove_prefix(5);
            while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
                raw.remove_prefix(1);
            }
        }
    }
    return std::string(raw);
}

std::string NormalizeFileKey(std::string_view raw) {
    const std::string s = StripFilePrefix(raw);
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '_') out.push_back(' ');
        else out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::wstring LowerAsciiWide(std::wstring_view w) {
    std::wstring out(w);
    for (wchar_t& c : out) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
    }
    return out;
}

std::string UrlEncodeComponent(std::string_view s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3 / 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == ':' || c == '|') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('_');
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

std::string SafeJsonString(const nlohmann::json& j, const char* key, const char* fallback = "") {
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

bool HttpGetBytes(HINTERNET connect, const std::wstring& path_and_query, bool secure,
                  std::string& out_body, DWORD& status_out, std::string& err_out,
                  const std::atomic<bool>* cancel_flag = nullptr,
                  size_t max_bytes = 4 * 1024 * 1024) {
    status_out = 0;
    out_body.clear();
    if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
        err_out = "Cancelled";
        return false;
    }

    WinHttpHandle req{WinHttpOpenRequest(connect, L"GET", path_and_query.c_str(), nullptr,
                                         WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         secure ? WINHTTP_FLAG_SECURE : 0)};
    if (!req.h) {
        err_out = "WinHttpOpenRequest failed, gle=" + std::to_string(GetLastError());
        return false;
    }

#ifdef WINHTTP_OPTION_DECOMPRESSION
    DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
    WinHttpSetOption(req.h, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
#endif

    if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req.h, nullptr)) {
        err_out = "WinHttp request failed, gle=" + std::to_string(GetLastError());
        return false;
    }

    if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
        err_out = "Cancelled";
        return false;
    }

    DWORD status = 0;
    DWORD slen = sizeof(status);
    if (!WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &slen, WINHTTP_NO_HEADER_INDEX)) {
        err_out = "WinHttpQueryHeaders failed, gle=" + std::to_string(GetLastError());
        return false;
    }
    status_out = status;
    if (status != 200) {
        err_out = "HTTP " + std::to_string(status);
        return false;
    }

    for (;;) {
        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            err_out = "Cancelled";
            return false;
        }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.h, &avail)) {
            err_out = "WinHttpQueryDataAvailable failed, gle=" + std::to_string(GetLastError());
            return false;
        }
        if (avail == 0) break;
        if (out_body.size() + avail > max_bytes) {
            err_out = "Response exceeded size limit";
            return false;
        }
        const size_t off = out_body.size();
        out_body.resize(off + avail);
        DWORD read = 0;
        if (!WinHttpReadData(req.h, out_body.data() + off, avail, &read)) {
            err_out = "WinHttpReadData failed, gle=" + std::to_string(GetLastError());
            return false;
        }
        out_body.resize(off + read);
        if (read == 0) break;
    }
    return true;
}

bool DecodeRasterImageBytes(IWICImagingFactory* wic, const std::string& bytes, int dst_size, BgraImage& out_img) {
    if (!wic || bytes.empty() || dst_size <= 0) return false;
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromMemory(
            reinterpret_cast<BYTE*>(const_cast<char*>(bytes.data())),
            static_cast<DWORD>(bytes.size())))) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec))) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return false;

    UINT src_w = 0;
    UINT src_h = 0;
    if (FAILED(frame->GetSize(&src_w, &src_h)) || src_w == 0 || src_h == 0) return false;
    // Guard against malformed/decompression-bomb raster dimensions.
    constexpr UINT kMaxDecodeDim = 8192u;
    constexpr uint64_t kMaxDecodePixels = 33554432ull;  // 32 MP cap
    if (src_w > kMaxDecodeDim || src_h > kMaxDecodeDim ||
        static_cast<uint64_t>(src_w) * static_cast<uint64_t>(src_h) > kMaxDecodePixels) {
        return false;
    }

    // Preserve aspect ratio with centered letterboxing onto a square dst_size x dst_size canvas.
    const double scale = std::min(static_cast<double>(dst_size) / static_cast<double>(src_w),
                                  static_cast<double>(dst_size) / static_cast<double>(src_h));
    const int scaled_w = std::clamp(static_cast<int>(std::lround(static_cast<double>(src_w) * scale)), 1, dst_size);
    const int scaled_h = std::clamp(static_cast<int>(std::lround(static_cast<double>(src_h) * scale)), 1, dst_size);

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler))) return false;
    if (FAILED(scaler->Initialize(frame.Get(), static_cast<UINT>(scaled_w), static_cast<UINT>(scaled_h),
                                  WICBitmapInterpolationModeFant))) {
        return false;
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    std::vector<uint8_t> scaled_bgra(static_cast<size_t>(scaled_w) * static_cast<size_t>(scaled_h) * 4u);
    if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(scaled_w) * 4u,
                                static_cast<UINT>(scaled_bgra.size()), scaled_bgra.data()))) {
        return false;
    }

    // Fill square canvas with tactical charcoal background (#0b0e14 -> B=20, G=14, R=11, A=255).
    out_img.width = dst_size;
    out_img.height = dst_size;
    out_img.bgra.resize(static_cast<size_t>(dst_size) * static_cast<size_t>(dst_size) * 4u);
    for (size_t i = 0; i < out_img.bgra.size(); i += 4) {
        out_img.bgra[i + 0] = 20;
        out_img.bgra[i + 1] = 14;
        out_img.bgra[i + 2] = 11;
        out_img.bgra[i + 3] = 255;
    }

    // Composite centered letterboxed raster icon and flatten alpha onto #0b0e14.
    const int off_x = (dst_size - scaled_w) / 2;
    const int off_y = (dst_size - scaled_h) / 2;
    for (int y = 0; y < scaled_h; ++y) {
        const uint8_t* src_row = scaled_bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(scaled_w) * 4u;
        uint8_t* dst_row = out_img.bgra.data() +
                           (static_cast<size_t>(off_y + y) * static_cast<size_t>(dst_size) +
                            static_cast<size_t>(off_x)) * 4u;
        for (int x = 0; x < scaled_w; ++x) {
            const float a = static_cast<float>(src_row[x * 4 + 3]) / 255.0f;
            const float inv = 1.0f - a;
            dst_row[x * 4 + 0] = static_cast<uint8_t>(std::clamp<int>(
                static_cast<int>(src_row[x * 4 + 0] * a + 20.0f * inv + 0.5f), 0, 255));
            dst_row[x * 4 + 1] = static_cast<uint8_t>(std::clamp<int>(
                static_cast<int>(src_row[x * 4 + 1] * a + 14.0f * inv + 0.5f), 0, 255));
            dst_row[x * 4 + 2] = static_cast<uint8_t>(std::clamp<int>(
                static_cast<int>(src_row[x * 4 + 2] * a + 11.0f * inv + 0.5f), 0, 255));
            dst_row[x * 4 + 3] = 255;
        }
    }
    return true;
}

// Reusable pure-software Direct2D 1.3 (WARP) SVG rasterizer — zero hardware GPU contact!
class SoftwareSvgRasterizer {
public:
    bool Init(int size) {
        if (size <= 0) return false;
        size_ = size;
        D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL actual{};
        ComPtr<ID3D11Device> d3d;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                       levels, _countof(levels),
                                       D3D11_SDK_VERSION, &d3d, &actual, nullptr);
        if (FAILED(hr) || !d3d) return false;

        ComPtr<IDXGIDevice> dxgi_dev;
        if (FAILED(d3d.As(&dxgi_dev))) return false;

        D2D1_FACTORY_OPTIONS opts{};
        ComPtr<ID2D1Factory6> factory;
        hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory6),
                               &opts, reinterpret_cast<void**>(factory.GetAddressOf()));
        if (FAILED(hr) || !factory) return false;

        ComPtr<ID2D1Device5> d2d_dev;
        if (FAILED(factory->CreateDevice(dxgi_dev.Get(), &d2d_dev)) || !d2d_dev) return false;

        if (FAILED(d2d_dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc_)) || !dc_) return false;

        D2D1_BITMAP_PROPERTIES1 target_props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(dc_->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(size_), static_cast<UINT32>(size_)),
                                     nullptr, 0, &target_props, &target_bmp_))) {
            return false;
        }

        D2D1_BITMAP_PROPERTIES1 read_props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(dc_->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(size_), static_cast<UINT32>(size_)),
                                     nullptr, 0, &read_props, &cpu_bmp_))) {
            return false;
        }

        dc_->SetTarget(target_bmp_.Get());
        return true;
    }

    bool Rasterize(const std::string& svg_bytes, BgraImage& out_img) {
        if (!dc_ || !target_bmp_ || !cpu_bmp_ || svg_bytes.empty()) return false;

        HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, svg_bytes.size());
        if (!hmem) return false;
        void* ptr = GlobalLock(hmem);
        if (!ptr) {
            GlobalFree(hmem);
            return false;
        }
        std::memcpy(ptr, svg_bytes.data(), svg_bytes.size());
        GlobalUnlock(hmem);

        ComPtr<IStream> stream;
        if (FAILED(CreateStreamOnHGlobal(hmem, TRUE, &stream)) || !stream) {
            GlobalFree(hmem);
            return false;
        }

        const float sz = static_cast<float>(size_);
        ComPtr<ID2D1SvgDocument> doc;
        if (FAILED(dc_->CreateSvgDocument(stream.Get(), D2D1::SizeF(sz, sz), &doc)) || !doc) {
            return false;
        }

        // Preserve aspect ratio with centered letterboxing inside the square viewport.
        D2D1::Matrix3x2F xform = D2D1::Matrix3x2F::Identity();
        ComPtr<ID2D1SvgElement> root;
        doc->GetRoot(&root);
        if (root) {
            const bool has_vb = root->IsAttributeSpecified(L"viewBox") != FALSE;
            const bool has_w_attr = root->IsAttributeSpecified(L"width") != FALSE;
            const bool has_h_attr = root->IsAttributeSpecified(L"height") != FALSE;
            D2D1_SVG_LENGTH w_len{};
            D2D1_SVG_LENGTH h_len{};
            const bool has_w = SUCCEEDED(root->GetAttributeValue(L"width", &w_len)) &&
                               w_len.value > 0.0f && w_len.units != D2D1_SVG_LENGTH_UNITS_PERCENTAGE;
            const bool has_h = SUCCEEDED(root->GetAttributeValue(L"height", &h_len)) &&
                               h_len.value > 0.0f && h_len.units != D2D1_SVG_LENGTH_UNITS_PERCENTAGE;
            if (has_vb) {
                // Remove both pixel and percentage width/height attributes so viewBox scales cleanly to viewport.
                if (has_w_attr) root->RemoveAttribute(L"width");
                if (has_h_attr) root->RemoveAttribute(L"height");
                D2D1_SVG_PRESERVE_ASPECT_RATIO par{};
                par.defer = FALSE;
                par.align = D2D1_SVG_ASPECT_ALIGN_X_MID_Y_MID;
                par.meetOrSlice = D2D1_SVG_ASPECT_SCALING_MEET;
                root->SetAttributeValue(L"preserveAspectRatio", par);
            } else if (has_w && has_h) {
                const float scale = std::min(sz / w_len.value, sz / h_len.value);
                const float tx = (sz - w_len.value * scale) * 0.5f;
                const float ty = (sz - h_len.value * scale) * 0.5f;
                xform = D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(tx, ty);
            }
        }

        dc_->BeginDraw();
        dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        dc_->Clear(D2D1::ColorF(11.0f / 255.0f, 14.0f / 255.0f, 20.0f / 255.0f, 1.0f));  // Tactical charcoal #0b0e14
        dc_->SetTransform(xform);
        dc_->DrawSvgDocument(doc.Get());
        if (FAILED(dc_->EndDraw())) return false;

        if (FAILED(cpu_bmp_->CopyFromBitmap(nullptr, target_bmp_.Get(), nullptr))) return false;

        D2D1_MAPPED_RECT mapped{};
        if (FAILED(cpu_bmp_->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;

        out_img.width = size_;
        out_img.height = size_;
        out_img.bgra.resize(static_cast<size_t>(size_) * static_cast<size_t>(size_) * 4u);
        const size_t row_bytes = static_cast<size_t>(size_) * 4u;
        int non_bg_pixels = 0;
        for (int y = 0; y < size_; ++y) {
            uint8_t* dst = out_img.bgra.data() + static_cast<size_t>(y) * row_bytes;
            const uint8_t* src = mapped.bits + static_cast<size_t>(y) * mapped.pitch;
            std::memcpy(dst, src, row_bytes);
            for (int x = 0; x < size_; ++x) {
                const int db = std::abs(static_cast<int>(dst[x * 4 + 0]) - 20);
                const int dg = std::abs(static_cast<int>(dst[x * 4 + 1]) - 14);
                const int dr = std::abs(static_cast<int>(dst[x * 4 + 2]) - 11);
                if (db > 3 || dg > 3 || dr > 3) {
                    ++non_bg_pixels;
                }
                dst[x * 4 + 3] = 255;
            }
        }
        cpu_bmp_->Unmap();
        if (non_bg_pixels == 0) {
            // Empty or unsupported SVG produced a completely blank canvas; reject so it never poisons disk cache.
            out_img = {};
            return false;
        }
        return true;
    }

private:
    int size_ = 96;
    ComPtr<ID2D1DeviceContext5> dc_;
    ComPtr<ID2D1Bitmap1> target_bmp_;
    ComPtr<ID2D1Bitmap1> cpu_bmp_;
};

bool LooksLikeSvg(const std::string& payload) {
    const size_t probe_len = std::min<size_t>(payload.size(), 4096u);
    const std::string_view head(payload.data(), probe_len);
    return (head.find("<svg") != std::string_view::npos) ||
           (head.find("<SVG") != std::string_view::npos);
}

}  // namespace

bool WikiIconFetcher::RasterizeSvgToBgra(const std::string& svg_bytes, int dst_size, BgraImage& out_img) {
    SoftwareSvgRasterizer rast;
    if (!rast.Init(dst_size)) return false;
    return rast.Rasterize(svg_bytes, out_img);
}

WikiIconFetchResult WikiIconFetcher::FetchMissingIcons(
    const std::vector<StratagemEntry>& entries,
    const std::filesystem::path& game_icon_cache_dir,
    const std::filesystem::path& wiki_icons_dir,
    const std::atomic<bool>& cancel_flag,
    std::function<void(int done, int total)> on_progress) {
    (void)game_icon_cache_dir;  // Keep wiki_icons_dir self-sufficient regardless of game_icon_cache_dir.

    WikiIconFetchResult res{};
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.ok = false;
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    struct TargetItem {
        std::string id;
        std::string wiki_image;  // Stripped of any leading "File:" prefix
        std::string norm_key;
    };
    std::vector<TargetItem> targets;
    std::unordered_set<std::string> seen_ids;
    std::error_code ec;
    for (const auto& e : entries) {
        if (e.id.empty() || e.wiki_image.empty()) continue;
        if (!seen_ids.insert(e.id).second) continue;

        const auto wiki_png = wiki_icons_dir / Utf8ToWide(e.id + ".png");
        if (std::filesystem::exists(wiki_png, ec) && !ec) {
            ++res.skipped_count;
            continue;
        }
        const std::string clean_img = StripFilePrefix(e.wiki_image);
        if (clean_img.empty()) continue;
        targets.push_back({e.id, clean_img, NormalizeFileKey(clean_img)});
    }

    res.requested_count = static_cast<int>(targets.size());
    if (targets.empty()) {
        res.ok = true;
        return res;
    }

    SoftwareSvgRasterizer svg_rast;
    const bool svg_ok = svg_rast.Init(96);
    FastScreenCapturer png_saver;
    ComPtr<IWICImagingFactory> wic;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));

    WinHttpHandle session{WinHttpOpen(L"HD2StratagemWheel/1.0",
                                      WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (!session.h) {
        res.error = "WinHttpOpen failed, gle=" + std::to_string(GetLastError());
        return res;
    }
    WinHttpSetTimeouts(session.h, 8000, 8000, 10000, 15000);

    // Per-(host, port) WinHttpConnect pool declared AFTER session so handles close before session.
    std::unordered_map<std::wstring, WinHttpHandle> conn_pool;
    auto get_conn = [&](const std::wstring& host, INTERNET_PORT port) -> HINTERNET {
        const std::wstring key = LowerAsciiWide(host) + L":" + std::to_wstring(port);
        auto it = conn_pool.find(key);
        if (it != conn_pool.end()) return it->second.h;
        WinHttpHandle h{WinHttpConnect(session.h, host.c_str(), port, 0)};
        if (!h.h) return nullptr;
        HINTERNET raw = h.h;
        conn_pool.emplace(key, std::move(h));
        return raw;
    };

    HINTERNET wiki_conn = get_conn(L"helldivers.wiki.gg", INTERNET_DEFAULT_HTTPS_PORT);
    if (!wiki_conn) {
        res.error = "WinHttpConnect failed, gle=" + std::to_string(GetLastError());
        return res;
    }

    // 1. Batch-resolve image URLs via MediaWiki imageinfo API (25 files per request, following redirects).
    std::unordered_map<std::string, std::string> url_by_norm;
    constexpr size_t kBatchSize = 25;
    for (size_t start = 0; start < targets.size(); start += kBatchSize) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            res.ok = false;
            res.cancelled = true;
            res.error = "Cancelled";
            return res;
        }
        const size_t end = std::min(targets.size(), start + kBatchSize);
        std::string titles_param;
        for (size_t i = start; i < end; ++i) {
            if (i > start) titles_param.push_back('|');
            titles_param += "File:";
            titles_param += targets[i].wiki_image;
        }
        const std::string api_path =
            "/api.php?action=query&titles=" + UrlEncodeComponent(titles_param) +
            "&prop=imageinfo&iiprop=url&redirects=1&format=json";
        std::string json_body;
        DWORD status = 0;
        std::string err;
        if (!HttpGetBytes(wiki_conn, Utf8ToWide(api_path), true, json_body, status, err, &cancel_flag)) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                res.ok = false;
                res.cancelled = true;
                res.error = "Cancelled";
                return res;
            }
            if (url_by_norm.empty()) {
                res.error = "Wiki imageinfo query failed: " + err;
                return res;
            }
            continue;
        }

        try {
            const auto root = nlohmann::json::parse(json_body);
            if (!root.contains("query") || !root["query"].is_object()) continue;
            const auto& q = root["query"];

            std::unordered_map<std::string, std::string> alias_to_target;
            auto record_mappings = [&](const char* field) {
                if (!q.contains(field) || !q[field].is_array()) return;
                for (const auto& m : q[field]) {
                    if (!m.is_object()) continue;
                    const std::string from = SafeJsonString(m, "from");
                    const std::string to = SafeJsonString(m, "to");
                    if (from.empty() || to.empty()) continue;
                    const std::string nf = NormalizeFileKey(from);
                    const std::string nt = NormalizeFileKey(to);
                    if (!nf.empty() && !nt.empty() && nf != nt) {
                        alias_to_target[nf] = nt;
                    }
                }
            };
            record_mappings("normalized");
            record_mappings("redirects");

            if (q.contains("pages") && q["pages"].is_object()) {
                for (const auto& [page_id, page] : q["pages"].items()) {
                    (void)page_id;
                    if (!page.is_object()) continue;
                    const std::string title = SafeJsonString(page, "title");
                    if (!page.contains("imageinfo") || !page["imageinfo"].is_array() ||
                        page["imageinfo"].empty()) {
                        continue;
                    }
                    const auto& ii = page["imageinfo"][0];
                    if (!ii.is_object()) continue;
                    const std::string img_url = SafeJsonString(ii, "url");
                    if (!title.empty() && !img_url.empty()) {
                        url_by_norm[NormalizeFileKey(title)] = img_url;
                    }
                }
            }

            // Propagate resolved URLs back across normalized + redirect chains to the originally requested keys.
            for (const auto& [from_key, first_to] : alias_to_target) {
                std::string cur = first_to;
                for (int hop = 0; hop < 8; ++hop) {
                    auto next = alias_to_target.find(cur);
                    if (next == alias_to_target.end()) break;
                    cur = next->second;
                }
                auto uit = url_by_norm.find(cur);
                if (uit != url_by_norm.end() && !uit->second.empty()) {
                    url_by_norm[from_key] = uit->second;
                }
            }
        } catch (...) {
        }
    }

    std::filesystem::create_directories(wiki_icons_dir, ec);

    // 2. Download, rasterize to 96x96 BGRA, and persist to wiki_icons_dir/{id}.png.
    int processed = 0;
    bool cancelled = false;
    for (const auto& t : targets) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            cancelled = true;
            break;
        }

        auto uit = url_by_norm.find(t.norm_key);
        if (uit == url_by_norm.end() || uit->second.empty()) {
            ++res.failed_count;
            ++processed;
            if (on_progress) on_progress(processed, res.requested_count);
            continue;
        }

        const std::wstring wurl = Utf8ToWide(uit->second);
        const size_t buf_cap = std::max<size_t>(2048u, wurl.size() + 64u);
        std::wstring host_buf(buf_cap, L'\0');
        std::wstring path_buf(buf_cap, L'\0');
        std::wstring extra_buf(buf_cap, L'\0');

        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        uc.lpszHostName = host_buf.data();
        uc.dwHostNameLength = static_cast<DWORD>(host_buf.size());
        uc.lpszUrlPath = path_buf.data();
        uc.dwUrlPathLength = static_cast<DWORD>(path_buf.size());
        uc.lpszExtraInfo = extra_buf.data();
        uc.dwExtraInfoLength = static_cast<DWORD>(extra_buf.size());
        if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
            ++res.failed_count;
            ++processed;
            if (on_progress) on_progress(processed, res.requested_count);
            continue;
        }

        const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
        const bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
        const bool is_http = (uc.nScheme == INTERNET_SCHEME_HTTP);
        if (host.empty() || (!is_https && !is_http)) {
            ++res.failed_count;
            ++processed;
            if (on_progress) on_progress(processed, res.requested_count);
            continue;
        }

        std::wstring req_path(uc.lpszUrlPath, uc.dwUrlPathLength);
        if (req_path.empty()) req_path = L"/";
        if (uc.dwExtraInfoLength > 0 && uc.lpszExtraInfo) {
            std::wstring extra(uc.lpszExtraInfo, uc.dwExtraInfoLength);
            const size_t hash_pos = extra.find(L'#');
            if (hash_pos != std::wstring::npos) {
                extra.resize(hash_pos);
            }
            req_path += extra;
        }

        const INTERNET_PORT port =
            (uc.nPort != 0) ? uc.nPort : (is_https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT);
        HINTERNET conn_to_use = get_conn(host, port);

        std::string payload;
        DWORD status = 0;
        std::string err;
        bool icon_ok = false;
        BgraImage img;
        if (conn_to_use &&
            HttpGetBytes(conn_to_use, req_path, is_https, payload, status, err, &cancel_flag, 2 * 1024 * 1024) &&
            !payload.empty()) {
            if (LooksLikeSvg(payload) && svg_ok) {
                icon_ok = svg_rast.Rasterize(payload, img);
            } else {
                icon_ok = DecodeRasterImageBytes(wic.Get(), payload, 96, img);
            }
        }

        if (cancel_flag.load(std::memory_order_acquire)) {
            cancelled = true;
            break;
        }

        if (icon_ok && !img.Empty()) {
            std::string save_err;
            if (png_saver.SavePng(img, wiki_icons_dir / Utf8ToWide(t.id + ".png"), save_err)) {
                res.fetched_icons.emplace_back(t.id, std::move(img));
                ++res.downloaded_count;
            } else {
                ++res.failed_count;
            }
        } else {
            ++res.failed_count;
        }

        ++processed;
        if (on_progress) on_progress(processed, res.requested_count);
    }

    if (cancelled || cancel_flag.load(std::memory_order_acquire)) {
        res.ok = false;
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    res.ok = (res.downloaded_count > 0 || res.failed_count == 0);
    if (!res.ok && res.error.empty()) {
        res.error = "Failed to download/rasterize Wiki icons";
    }
    return res;
}

}  // namespace hd2
