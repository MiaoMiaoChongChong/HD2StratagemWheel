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
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace hd2 {

using Microsoft::WRL::ComPtr;

namespace {

struct WinHttpHandle {
    HINTERNET h = nullptr;
    ~WinHttpHandle() {
        if (h) WinHttpCloseHandle(h);
    }
};

std::string NormalizeFileKey(std::string_view raw) {
    std::string s(raw);
    // Strip optional "File:" prefix
    if (s.size() >= 5) {
        std::string pfx = s.substr(0, 5);
        for (char& c : pfx) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (pfx == "file:") s.erase(0, 5);
    }
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '_') out.push_back(' ');
        else out.push_back(static_cast<char>(std::tolower(c)));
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

bool HttpGetBytes(HINTERNET connect, const std::wstring& path_and_query, bool secure,
                  std::string& out_body, DWORD& status_out, std::string& err_out,
                  size_t max_bytes = 4 * 1024 * 1024) {
    status_out = 0;
    out_body.clear();
    WinHttpHandle req{WinHttpOpenRequest(connect, L"GET", path_and_query.c_str(), nullptr,
                                         WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         secure ? WINHTTP_FLAG_SECURE : 0)};
    if (!req.h) {
        err_out = "WinHttpOpenRequest failed, gle=" + std::to_string(GetLastError());
        return false;
    }

    if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req.h, nullptr)) {
        err_out = "WinHttp request failed, gle=" + std::to_string(GetLastError());
        return false;
    }

    DWORD status = 0;
    DWORD slen = sizeof(status);
    WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &slen, WINHTTP_NO_HEADER_INDEX);
    status_out = status;
    if (status != 200) {
        err_out = "HTTP " + std::to_string(status);
        return false;
    }

    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.h, &avail) || avail == 0) break;
        if (out_body.size() + avail > max_bytes) {
            err_out = "Response exceeded size limit";
            return false;
        }
        const size_t off = out_body.size();
        out_body.resize(off + avail);
        DWORD read = 0;
        if (!WinHttpReadData(req.h, out_body.data() + off, avail, &read)) {
            err_out = "WinHttpReadData failed";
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

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler))) return false;
    if (FAILED(scaler->Initialize(frame.Get(), static_cast<UINT>(dst_size), static_cast<UINT>(dst_size),
                                  WICBitmapInterpolationModeFant))) {
        return false;
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(scaler.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    out_img.width = dst_size;
    out_img.height = dst_size;
    out_img.bgra.resize(static_cast<size_t>(dst_size) * static_cast<size_t>(dst_size) * 4u);
    if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(dst_size) * 4u,
                                static_cast<UINT>(out_img.bgra.size()), out_img.bgra.data()))) {
        out_img = {};
        return false;
    }
    // Flatten transparent pixels onto dark tactical background (#0b0e14)
    for (size_t i = 0; i < out_img.bgra.size(); i += 4) {
        const float a = static_cast<float>(out_img.bgra[i + 3]) / 255.0f;
        const float inv = 1.0f - a;
        out_img.bgra[i + 0] = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(out_img.bgra[i + 0] * a + 20.0f * inv + 0.5f), 0, 255));
        out_img.bgra[i + 1] = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(out_img.bgra[i + 1] * a + 14.0f * inv + 0.5f), 0, 255));
        out_img.bgra[i + 2] = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(out_img.bgra[i + 2] * a + 11.0f * inv + 0.5f), 0, 255));
        out_img.bgra[i + 3] = 255;
    }
    return true;
}

// Reusable pure-software Direct2D 1.3 (WARP) SVG rasterizer — zero hardware GPU contact!
class SoftwareSvgRasterizer {
public:
    bool Init(int size) {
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

        // Normalize root width/height vs viewBox so every icon fills the 96x96 square cleanly.
        D2D1::Matrix3x2F xform = D2D1::Matrix3x2F::Identity();
        ComPtr<ID2D1SvgElement> root;
        doc->GetRoot(&root);
        if (root) {
            const bool has_vb = root->IsAttributeSpecified(L"viewBox") != FALSE;
            D2D1_SVG_LENGTH w_len{};
            D2D1_SVG_LENGTH h_len{};
            const bool has_w = SUCCEEDED(root->GetAttributeValue(L"width", &w_len)) &&
                               w_len.value > 0.0f && w_len.units != D2D1_SVG_LENGTH_UNITS_PERCENTAGE;
            const bool has_h = SUCCEEDED(root->GetAttributeValue(L"height", &h_len)) &&
                               h_len.value > 0.0f && h_len.units != D2D1_SVG_LENGTH_UNITS_PERCENTAGE;
            if (has_vb) {
                if (has_w) root->RemoveAttribute(L"width");
                if (has_h) root->RemoveAttribute(L"height");
            } else if (has_w && has_h) {
                xform = D2D1::Matrix3x2F::Scale(sz / w_len.value, sz / h_len.value);
            }
        }

        dc_->BeginDraw();
        dc_->SetTransform(D2D1::Matrix3x2F::Identity());
        dc_->Clear(D2D1::ColorF(0.043f, 0.055f, 0.078f, 1.0f));  // Tactical charcoal background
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
        for (int y = 0; y < size_; ++y) {
            uint8_t* dst = out_img.bgra.data() + static_cast<size_t>(y) * row_bytes;
            const uint8_t* src = mapped.bits + static_cast<size_t>(y) * mapped.pitch;
            std::memcpy(dst, src, row_bytes);
            for (int x = 0; x < size_; ++x) {
                dst[x * 4 + 3] = 255;
            }
        }
        cpu_bmp_->Unmap();
        return true;
    }

private:
    int size_ = 96;
    ComPtr<ID2D1DeviceContext5> dc_;
    ComPtr<ID2D1Bitmap1> target_bmp_;
    ComPtr<ID2D1Bitmap1> cpu_bmp_;
};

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
    WikiIconFetchResult res{};

    struct TargetItem {
        std::string id;
        std::string wiki_image;
        std::string norm_key;
    };
    std::vector<TargetItem> targets;
    std::error_code ec;
    for (const auto& e : entries) {
        if (e.id.empty() || e.wiki_image.empty()) continue;
        const auto game_png = game_icon_cache_dir / (e.id + ".png");
        const auto wiki_png = wiki_icons_dir / (e.id + ".png");
        if (std::filesystem::exists(game_png, ec) || std::filesystem::exists(wiki_png, ec)) {
            ++res.skipped_count;
            continue;
        }
        targets.push_back({e.id, e.wiki_image, NormalizeFileKey(e.wiki_image)});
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

    WinHttpHandle wiki_conn{WinHttpConnect(session.h, L"helldivers.wiki.gg", INTERNET_DEFAULT_HTTPS_PORT, 0)};
    if (!wiki_conn.h) {
        res.error = "WinHttpConnect failed, gle=" + std::to_string(GetLastError());
        return res;
    }

    // 1. Batch-resolve image URLs via MediaWiki imageinfo API (40 files per request).
    std::unordered_map<std::string, std::string> url_by_norm;
    constexpr size_t kBatchSize = 40;
    for (size_t start = 0; start < targets.size(); start += kBatchSize) {
        if (cancel_flag.load(std::memory_order_acquire)) {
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
            "&prop=imageinfo&iiprop=url&format=json";
        std::string json_body;
        DWORD status = 0;
        std::string err;
        if (!HttpGetBytes(wiki_conn.h, Utf8ToWide(api_path), true, json_body, status, err)) {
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
            if (!q.contains("pages") || !q["pages"].is_object()) continue;
            for (const auto& [page_id, page] : q["pages"].items()) {
                if (!page.is_object()) continue;
                const std::string title = page.value("title", "");
                if (!page.contains("imageinfo") || !page["imageinfo"].is_array() || page["imageinfo"].empty()) {
                    continue;
                }
                const auto& ii = page["imageinfo"][0];
                const std::string img_url = ii.value("url", "");
                if (!title.empty() && !img_url.empty()) {
                    url_by_norm[NormalizeFileKey(title)] = img_url;
                }
            }
        } catch (...) {
        }
    }

    std::filesystem::create_directories(wiki_icons_dir, ec);

    // 2. Download, rasterize to 96x96 BGRA, and persist to data/wiki_icons/{id}.png.
    int processed = 0;
    for (const auto& t : targets) {
        if (cancel_flag.load(std::memory_order_acquire)) break;

        auto uit = url_by_norm.find(t.norm_key);
        if (uit == url_by_norm.end() || uit->second.empty()) {
            ++res.failed_count;
            ++processed;
            if (on_progress) on_progress(processed, res.requested_count);
            continue;
        }

        const std::wstring wurl = Utf8ToWide(uit->second);
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t host_buf[256]{};
        wchar_t path_buf[1024]{};
        uc.lpszHostName = host_buf;
        uc.dwHostNameLength = _countof(host_buf);
        uc.lpszUrlPath = path_buf;
        uc.dwUrlPathLength = _countof(path_buf);
        if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
            ++res.failed_count;
            ++processed;
            if (on_progress) on_progress(processed, res.requested_count);
            continue;
        }

        const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
        const std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
        const bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);

        WinHttpHandle alt_conn;
        HINTERNET conn_to_use = wiki_conn.h;
        if (host != L"helldivers.wiki.gg" || !is_https || uc.nPort != INTERNET_DEFAULT_HTTPS_PORT) {
            alt_conn.h = WinHttpConnect(session.h, host.c_str(), uc.nPort, 0);
            conn_to_use = alt_conn.h;
        }

        std::string payload;
        DWORD status = 0;
        std::string err;
        bool icon_ok = false;
        BgraImage img;
        if (conn_to_use && HttpGetBytes(conn_to_use, path, is_https, payload, status, err, 2 * 1024 * 1024) && !payload.empty()) {
            const bool looks_svg = (payload.find("<svg") != std::string::npos);
            if (looks_svg && svg_ok) {
                icon_ok = svg_rast.Rasterize(payload, img);
            } else {
                icon_ok = DecodeRasterImageBytes(wic.Get(), payload, 96, img);
            }
        }

        if (icon_ok && !img.Empty()) {
            std::string save_err;
            png_saver.SavePng(img, wiki_icons_dir / (t.id + ".png"), save_err);
            res.fetched_icons.emplace_back(t.id, std::move(img));
            ++res.downloaded_count;
        } else {
            ++res.failed_count;
        }

        ++processed;
        if (on_progress) on_progress(processed, res.requested_count);
    }

    res.ok = (res.downloaded_count > 0 || res.failed_count == 0);
    if (!res.ok && res.error.empty()) {
        res.error = "Failed to download/rasterize Wiki icons";
    }
    return res;
}

}  // namespace hd2
