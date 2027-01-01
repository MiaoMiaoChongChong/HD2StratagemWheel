#include "updater.hpp"

#include "types.hpp"

#include <bcrypt.h>
#include <nlohmann/json.hpp>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <vector>

namespace hd2 {

namespace {

constexpr wchar_t kStagingPrefix[] = L"HD2StratagemWheel_update_";
constexpr size_t kMaxApiBodyBytes = 2u * 1024u * 1024u;
constexpr uint64_t kMaxZipBytes = 100ull * 1024ull * 1024ull;
constexpr int kMaxRedirectHops = 8;

struct WinHttpHandle {
    HINTERNET h = nullptr;

    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET handle) : h(handle) {}
    ~WinHttpHandle() { Reset(); }

    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;

    WinHttpHandle(WinHttpHandle&& other) noexcept : h(other.h) { other.h = nullptr; }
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

std::string TrimAscii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return std::string(s);
}

std::string LowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    }
    return out;
}

bool IsHexChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool IsValidSha256Hex(std::string_view s) {
    if (s.size() != 64) return false;
    for (char c : s) {
        if (!IsHexChar(c)) return false;
    }
    return true;
}

bool IsCancelled(const std::atomic<bool>* cancel_flag) {
    return cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire);
}

bool WriteUtf8File(const std::filesystem::path& path, const std::string& content, bool with_bom, std::string& err_out) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        err_out = "Failed to open file for writing: " + WideToUtf8(path.wstring());
        return false;
    }
    if (with_bom) {
        static constexpr unsigned char kBom[3] = {0xEF, 0xBB, 0xBF};
        ofs.write(reinterpret_cast<const char*>(kBom), 3);
    }
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
    if (!ofs) {
        err_out = "Failed writing file: " + WideToUtf8(path.wstring());
        return false;
    }
    return true;
}

std::wstring GetPowerShellExePath() {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sys_dir, _countof(sys_dir));
    if (n > 0 && n < _countof(sys_dir)) {
        std::filesystem::path ps = std::filesystem::path(sys_dir) / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
        std::error_code ec;
        if (std::filesystem::exists(ps, ec) && !ec) {
            return ps.wstring();
        }
    }
    return L"powershell.exe";
}

struct ParsedUrl {
    bool https = false;
    std::wstring host;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    std::wstring path_and_query;
};

bool CrackHttpsUrl(std::string_view url_utf8, ParsedUrl& out) {
    out = {};
    const std::wstring wurl = Utf8ToWide(url_utf8);
    if (wurl.empty()) return false;

    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = static_cast<DWORD>(-1);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        return false;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS || uc.dwHostNameLength == 0) {
        return false;
    }

    out.https = true;
    out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    out.port = (uc.nPort != 0) ? uc.nPort : INTERNET_DEFAULT_HTTPS_PORT;
    if (uc.dwUrlPathLength > 0 && uc.lpszUrlPath) {
        out.path_and_query.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    } else {
        out.path_and_query = L"/";
    }
    if (uc.dwExtraInfoLength > 0 && uc.lpszExtraInfo) {
        out.path_and_query.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }
    return true;
}

std::string ResolveRedirectUrl(const std::string& current_url, const std::string& location) {
    const std::string loc = TrimAscii(location);
    if (loc.empty()) return {};
    const std::string low = LowerAscii(loc);
    if (low.rfind("https://", 0) == 0 || low.rfind("http://", 0) == 0) {
        return loc;
    }
    ParsedUrl base{};
    if (!CrackHttpsUrl(current_url, base)) return {};
    if (!loc.empty() && loc.front() == '/') {
        return "https://" + WideToUtf8(base.host) + loc;
    }
    return "https://" + WideToUtf8(base.host) + "/" + loc;
}

WinHttpHandle OpenUpdaterSession(std::string& err_out) {
    const std::wstring ua = std::wstring(L"HD2StratagemWheel/") + HD2_APP_VERSION_W;
    WinHttpHandle session{WinHttpOpen(ua.c_str(),
                                      WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME,
                                      WINHTTP_NO_PROXY_BYPASS,
                                      0)};
    if (!session.h) {
        session.Reset(WinHttpOpen(ua.c_str(),
                                  WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS,
                                  0));
    }
    if (!session.h) {
        err_out = "WinHttpOpen failed, gle=" + std::to_string(GetLastError());
        return {};
    }
    WinHttpSetTimeouts(session.h, 10000, 10000, 15000, 25000);
    return session;
}

std::string QueryResponseHeaderUtf8(HINTERNET req, DWORD query_flag) {
    DWORD len = 0;
    WinHttpQueryHeaders(req, query_flag, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &len, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) return {};
    std::wstring buf(len / sizeof(wchar_t) + 1, L'\0');
    if (!WinHttpQueryHeaders(req, query_flag, WINHTTP_HEADER_NAME_BY_INDEX,
                             buf.data(), &len, WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    buf.resize(len / sizeof(wchar_t));
    while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
    return WideToUtf8(buf);
}

bool HttpGetToMemory(HINTERNET session,
                     const std::string& initial_url,
                     const std::wstring& extra_headers,
                     bool follow_redirects,
                     const std::atomic<bool>* cancel_flag,
                     std::string& out_body,
                     DWORD& out_status,
                     std::string& out_location,
                     std::string& err_out) {
    out_body.clear();
    out_status = 0;
    out_location.clear();

    std::string url = initial_url;
    for (int hop = 0; hop <= kMaxRedirectHops; ++hop) {
        if (IsCancelled(cancel_flag)) {
            err_out = "Cancelled";
            return false;
        }
        if (!IsTrustedGitHubUrl(url)) {
            err_out = "Untrusted URL rejected: " + url;
            return false;
        }
        ParsedUrl pu{};
        if (!CrackHttpsUrl(url, pu)) {
            err_out = "Invalid HTTPS URL: " + url;
            return false;
        }

        WinHttpHandle connect{WinHttpConnect(session, pu.host.c_str(), pu.port, 0)};
        if (!connect.h) {
            err_out = "WinHttpConnect failed, gle=" + std::to_string(GetLastError());
            return false;
        }

        WinHttpHandle req{WinHttpOpenRequest(connect.h, L"GET", pu.path_and_query.c_str(), nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             WINHTTP_FLAG_SECURE)};
        if (!req.h) {
            err_out = "WinHttpOpenRequest failed, gle=" + std::to_string(GetLastError());
            return false;
        }

        // Handle redirects explicitly so every hop enforces HTTPS + GitHub host allow-list.
        DWORD disable_redir = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(req.h, WINHTTP_OPTION_DISABLE_FEATURE, &disable_redir, sizeof(disable_redir));

#ifdef WINHTTP_OPTION_DECOMPRESSION
        DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
        WinHttpSetOption(req.h, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
#endif

        const wchar_t* hdrs = extra_headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : extra_headers.c_str();
        const DWORD hdrs_len = extra_headers.empty() ? 0 : static_cast<DWORD>(extra_headers.size());
        if (!WinHttpSendRequest(req.h, hdrs, hdrs_len, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(req.h, nullptr)) {
            err_out = "WinHttp request failed, gle=" + std::to_string(GetLastError());
            return false;
        }

        if (IsCancelled(cancel_flag)) {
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
        out_status = status;

        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            out_location = ResolveRedirectUrl(url, QueryResponseHeaderUtf8(req.h, WINHTTP_QUERY_LOCATION));
            if (!follow_redirects) {
                return true;
            }
            if (out_location.empty()) {
                err_out = "HTTP " + std::to_string(status) + " without Location header";
                return false;
            }
            url = out_location;
            continue;
        }

        if (status != 200) {
            err_out = "HTTP " + std::to_string(status);
            return false;
        }

        for (;;) {
            if (IsCancelled(cancel_flag)) {
                err_out = "Cancelled";
                return false;
            }
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(req.h, &avail)) {
                err_out = "WinHttpQueryDataAvailable failed, gle=" + std::to_string(GetLastError());
                return false;
            }
            if (avail == 0) break;
            if (out_body.size() + avail > kMaxApiBodyBytes) {
                err_out = "API response exceeded safety size limit";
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

    err_out = "Too many HTTP redirects";
    return false;
}

bool HttpDownloadFile(HINTERNET session,
                      const std::string& initial_url,
                      const std::filesystem::path& dest_path,
                      uint64_t expected_size,
                      const std::atomic<bool>* cancel_flag,
                      const UpdateProgressCallback& on_progress,
                      uint64_t& out_written,
                      std::string& err_out) {
    out_written = 0;
    std::string url = initial_url;

    for (int hop = 0; hop <= kMaxRedirectHops; ++hop) {
        if (IsCancelled(cancel_flag)) {
            err_out = "Cancelled";
            return false;
        }
        if (!IsTrustedGitHubUrl(url)) {
            err_out = "Untrusted download URL rejected: " + url;
            return false;
        }
        ParsedUrl pu{};
        if (!CrackHttpsUrl(url, pu)) {
            err_out = "Invalid download URL: " + url;
            return false;
        }

        WinHttpHandle connect{WinHttpConnect(session, pu.host.c_str(), pu.port, 0)};
        if (!connect.h) {
            err_out = "WinHttpConnect failed, gle=" + std::to_string(GetLastError());
            return false;
        }

        WinHttpHandle req{WinHttpOpenRequest(connect.h, L"GET", pu.path_and_query.c_str(), nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             WINHTTP_FLAG_SECURE)};
        if (!req.h) {
            err_out = "WinHttpOpenRequest failed, gle=" + std::to_string(GetLastError());
            return false;
        }

        DWORD disable_redir = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(req.h, WINHTTP_OPTION_DISABLE_FEATURE, &disable_redir, sizeof(disable_redir));

        if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(req.h, nullptr)) {
            err_out = "WinHttp download request failed, gle=" + std::to_string(GetLastError());
            return false;
        }

        if (IsCancelled(cancel_flag)) {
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

        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            const std::string next = ResolveRedirectUrl(url, QueryResponseHeaderUtf8(req.h, WINHTTP_QUERY_LOCATION));
            if (next.empty()) {
                err_out = "Download HTTP " + std::to_string(status) + " missing Location header";
                return false;
            }
            url = next;
            continue;
        }

        if (status != 200) {
            err_out = "Download HTTP " + std::to_string(status);
            return false;
        }

        uint64_t content_len_bytes = 0;
        uint64_t total_bytes = expected_size;
        const std::string content_len_str = QueryResponseHeaderUtf8(req.h, WINHTTP_QUERY_CONTENT_LENGTH);
        if (!content_len_str.empty()) {
            try {
                const uint64_t parsed_len = std::stoull(content_len_str);
                if (parsed_len > 0) {
                    content_len_bytes = parsed_len;
                    total_bytes = parsed_len;
                }
            } catch (...) {
            }
        }
        if (total_bytes > kMaxZipBytes) {
            err_out = "Release archive exceeds 100 MB safety limit";
            return false;
        }

        std::error_code ec;
        if (dest_path.has_parent_path()) {
            std::filesystem::create_directories(dest_path.parent_path(), ec);
        }
        std::ofstream ofs(dest_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            err_out = "Cannot create temporary archive file: " + WideToUtf8(dest_path.wstring());
            return false;
        }

        if (on_progress) on_progress(UpdateStagePhase::Downloading, 0, total_bytes);
        uint64_t last_report_tick = GetTickCount64();

        std::vector<char> buf(64 * 1024);
        for (;;) {
            if (IsCancelled(cancel_flag)) {
                ofs.close();
                std::filesystem::remove(dest_path, ec);
                err_out = "Cancelled";
                return false;
            }
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(req.h, &avail)) {
                ofs.close();
                std::filesystem::remove(dest_path, ec);
                err_out = "WinHttpQueryDataAvailable failed, gle=" + std::to_string(GetLastError());
                return false;
            }
            if (avail == 0) break;

            DWORD remaining = avail;
            while (remaining > 0) {
                if (IsCancelled(cancel_flag)) {
                    ofs.close();
                    std::filesystem::remove(dest_path, ec);
                    err_out = "Cancelled";
                    return false;
                }
                const DWORD to_read = std::min<DWORD>(remaining, static_cast<DWORD>(buf.size()));
                DWORD read = 0;
                if (!WinHttpReadData(req.h, buf.data(), to_read, &read)) {
                    ofs.close();
                    std::filesystem::remove(dest_path, ec);
                    err_out = "WinHttpReadData failed, gle=" + std::to_string(GetLastError());
                    return false;
                }
                if (read == 0) {
                    remaining = 0;
                    break;
                }
                if (out_written + read > kMaxZipBytes) {
                    ofs.close();
                    std::filesystem::remove(dest_path, ec);
                    err_out = "Downloaded archive exceeded 100 MB safety limit";
                    return false;
                }
                ofs.write(buf.data(), static_cast<std::streamsize>(read));
                if (!ofs) {
                    ofs.close();
                    std::filesystem::remove(dest_path, ec);
                    err_out = "Disk write error while saving update archive";
                    return false;
                }
                out_written += read;
                remaining -= read;

                const uint64_t now_tick = GetTickCount64();
                if (on_progress && (now_tick - last_report_tick) >= 90u) {
                    last_report_tick = now_tick;
                    on_progress(UpdateStagePhase::Downloading, out_written, total_bytes);
                }
            }
        }

        ofs.flush();
        if (!ofs) {
            ofs.close();
            std::filesystem::remove(dest_path, ec);
            err_out = "Failed flushing update archive to disk";
            return false;
        }
        ofs.close();

        if (out_written == 0) {
            std::filesystem::remove(dest_path, ec);
            err_out = "Downloaded update archive is empty";
            return false;
        }
        if (expected_size > 0 && out_written != expected_size) {
            std::filesystem::remove(dest_path, ec);
            err_out = "Archive size mismatch (expected " + std::to_string(expected_size) +
                      " bytes, got " + std::to_string(out_written) + " bytes)";
            return false;
        }
        if (content_len_bytes > 0 && out_written != content_len_bytes) {
            std::filesystem::remove(dest_path, ec);
            err_out = "Archive download truncated (expected " + std::to_string(content_len_bytes) +
                      " bytes, got " + std::to_string(out_written) + " bytes)";
            return false;
        }
        if (on_progress) on_progress(UpdateStagePhase::Downloading, out_written, total_bytes > 0 ? total_bytes : out_written);
        return true;
    }

    err_out = "Too many HTTP redirects during download";
    return false;
}

bool ValidateExeHeader(const std::filesystem::path& exe_path, std::string& err_out) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(exe_path, ec);
    if (ec || sz < 64u * 1024u) {
        err_out = "Extracted HD2StratagemWheel.exe is missing or suspiciously small";
        return false;
    }
    std::ifstream ifs(exe_path, std::ios::binary);
    if (!ifs) {
        err_out = "Unable to open extracted HD2StratagemWheel.exe for validation";
        return false;
    }
    char mz[2]{};
    ifs.read(mz, 2);
    if (!ifs || mz[0] != 'M' || mz[1] != 'Z') {
        err_out = "Extracted HD2StratagemWheel.exe does not have a valid PE (MZ) header";
        return false;
    }
    return true;
}

bool RunHiddenPowerShellScript(const std::filesystem::path& script_path,
                               const std::atomic<bool>* cancel_flag,
                               DWORD timeout_ms,
                               std::string& err_out) {
    const std::wstring ps_exe = GetPowerShellExePath();
    std::wstring cmd = L"\"" + ps_exe +
                       L"\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" +
                       script_path.wstring() + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};

    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        err_out = "Failed to launch PowerShell helper, gle=" + std::to_string(GetLastError());
        return false;
    }

    const uint64_t start_tick = GetTickCount64();
    bool finished = false;
    while (!finished) {
        const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 100);
        if (wait_rc == WAIT_OBJECT_0) {
            finished = true;
            break;
        }
        if (IsCancelled(cancel_flag)) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            err_out = "Cancelled";
            return false;
        }
        if ((GetTickCount64() - start_tick) > timeout_ms) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            err_out = "PowerShell archive extraction timed out";
            return false;
        }
    }

    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (exit_code != 0) {
        err_out = "Archive extraction failed (exit code " + std::to_string(exit_code) + ")";
        return false;
    }
    return true;
}

std::string FetchSha256Sidecar(HINTERNET session,
                               const std::string& download_url,
                               const std::string& asset_name,
                               const std::atomic<bool>* cancel_flag) {
    std::vector<std::string> candidates;
    candidates.push_back(download_url + ".sha256");
    if (download_url.size() > 4 && LowerAscii(download_url.substr(download_url.size() - 4)) == ".zip") {
        candidates.push_back(download_url.substr(0, download_url.size() - 4) + ".sha256");
    }
    for (const auto& url : candidates) {
        if (IsCancelled(cancel_flag)) break;
        std::string sha_body;
        DWORD sha_status = 0;
        std::string sha_loc;
        std::string sha_err;
        if (HttpGetToMemory(session, url, L"", true, cancel_flag, sha_body, sha_status, sha_loc, sha_err)) {
            const std::string parsed = ParseSha256SidecarText(sha_body, asset_name);
            if (parsed.size() == 64) return parsed;
        }
    }
    return {};
}

}  // namespace

std::string SemVer::ToString() const {
    if (!valid) return {};
    return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
}

SemVer ParseSemVer(std::string_view raw) {
    SemVer out{};
    std::string s = TrimAscii(raw);
    if (s.empty()) return out;
    if (s.front() == 'v' || s.front() == 'V') {
        s.erase(s.begin());
    }
    if (s.empty()) return out;

    // Split off optional prerelease / build metadata (-rc.1, +meta)
    const size_t plus_pos = s.find('+');
    if (plus_pos != std::string::npos) {
        s.resize(plus_pos);
    }
    const size_t dash_pos = s.find('-');
    if (dash_pos != std::string::npos) {
        out.prerelease = true;
        s.resize(dash_pos);
    }
    if (s.empty()) return out;

    std::array<int, 3> parts{0, 0, 0};
    int part_idx = 0;
    size_t i = 0;
    while (i < s.size() && part_idx < 3) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) {
            return {};
        }
        int val = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
            val = val * 10 + (s[i] - '0');
            if (val > 1000000) return {};
            ++i;
        }
        parts[static_cast<size_t>(part_idx++)] = val;
        if (i < s.size()) {
            if (s[i] != '.') return {};
            ++i;
            if (i == s.size()) return {};  // Trailing dot like "1.3."
        }
    }
    if (i != s.size() || part_idx < 2) {
        return {};
    }

    out.major = parts[0];
    out.minor = parts[1];
    out.patch = parts[2];
    out.valid = true;
    return out;
}

int CompareSemVer(const SemVer& a, const SemVer& b) {
    if (a.major != b.major) return (a.major < b.major) ? -1 : 1;
    if (a.minor != b.minor) return (a.minor < b.minor) ? -1 : 1;
    if (a.patch != b.patch) return (a.patch < b.patch) ? -1 : 1;
    if (a.prerelease != b.prerelease) return a.prerelease ? -1 : 1;
    return 0;
}

bool IsNewerVersion(std::string_view current_ver, std::string_view remote_tag) {
    const SemVer cur = ParseSemVer(current_ver);
    const SemVer rem = ParseSemVer(remote_tag);
    if (!cur.valid || !rem.valid) return false;
    return CompareSemVer(cur, rem) < 0;
}

bool IsTrustedGitHubUrl(std::string_view url) {
    const std::string s = TrimAscii(url);
    const std::string low = LowerAscii(s);
    if (low.rfind("https://", 0) != 0) return false;

    const size_t host_start = 8;
    size_t auth_end = low.find_first_of("/?#", host_start);
    if (auth_end == std::string::npos) auth_end = low.size();
    if (auth_end <= host_start) return false;

    // Reject credentials in authority (e.g. https://github.com:pass@evil.com/...)
    std::string authority = low.substr(host_start, auth_end - host_start);
    if (authority.find('@') != std::string::npos) return false;

    // Allow only implicit default HTTPS port or explicit :443.
    const size_t colon = authority.find(':');
    if (colon != std::string::npos) {
        if (authority.substr(colon) != ":443") return false;
        authority.resize(colon);
    }
    if (authority.empty()) return false;

    if (authority == "github.com" ||
        authority == "api.github.com" ||
        authority == "codeload.github.com" ||
        authority == "objects.githubusercontent.com" ||
        authority == "release-assets.githubusercontent.com" ||
        authority == "github-releases.githubusercontent.com") {
        return true;
    }
    return false;
}

std::string ParseSha256SidecarText(std::string_view text, std::string_view expected_asset_name) {
    const std::string want_name = LowerAscii(TrimAscii(expected_asset_name));
    std::string fallback_hash;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string_view::npos) eol = text.size();
        std::string line = TrimAscii(text.substr(pos, eol - pos));
        pos = (eol < text.size()) ? (eol + 1) : text.size();
        if (line.size() < 64) continue;

        bool valid_hex = true;
        for (size_t i = 0; i < 64; ++i) {
            if (!IsHexChar(line[i])) {
                valid_hex = false;
                break;
            }
        }
        if (!valid_hex) continue;
        if (line.size() > 64 && line[64] != ' ' && line[64] != '\t') continue;

        const std::string digest = LowerAscii(line.substr(0, 64));
        if (fallback_hash.empty()) fallback_hash = digest;

        if (!want_name.empty() && line.size() > 64) {
            std::string rest = TrimAscii(line.substr(64));
            if (!rest.empty() && rest[0] == '*') rest = TrimAscii(rest.substr(1));
            const size_t slash = rest.find_last_of("/\\");
            if (slash != std::string::npos) rest = rest.substr(slash + 1);
            if (LowerAscii(rest) == want_name) {
                return digest;
            }
        }
    }
    return fallback_hash;
}

std::string ExtractSha256FromReleaseBody(std::string_view body) {
    const std::string low = LowerAscii(body);
    size_t pos = 0;
    while ((pos = low.find("sha256", pos)) != std::string::npos) {
        pos += 6;
        // Scan up to 128 chars after "sha256" for a contiguous 64-char hex digest.
        const size_t limit = std::min(low.size(), pos + 128);
        size_t i = pos;
        while (i < limit) {
            if (IsHexChar(low[i])) {
                size_t run_end = i;
                while (run_end < low.size() && IsHexChar(low[run_end])) {
                    ++run_end;
                }
                if (run_end - i == 64) {
                    return low.substr(i, 64);
                }
                i = run_end;
            } else {
                ++i;
            }
        }
    }
    return {};
}

bool ParseGitHubReleaseJson(const std::string& raw_json, ReleaseInfo& out, std::string& err_out) {
    out = {};
    try {
        const auto root = nlohmann::json::parse(raw_json);
        if (!root.is_object()) {
            err_out = "GitHub release JSON root is not an object";
            return false;
        }
        if (root.value("draft", false) || root.value("prerelease", false)) {
            err_out = "Latest release is marked draft or prerelease";
            return false;
        }

        out.tag_name = TrimAscii(root.value("tag_name", ""));
        const SemVer sv = ParseSemVer(out.tag_name);
        if (!sv.valid) {
            err_out = "Invalid release tag_name: " + out.tag_name;
            return false;
        }
        out.version = sv.ToString();
        out.title = TrimAscii(root.value("name", ""));
        if (out.title.empty()) out.title = out.tag_name;
        out.body = root.value("body", "");
        out.html_url = TrimAscii(root.value("html_url", ""));
        out.published_at = TrimAscii(root.value("published_at", ""));

        if (root.contains("assets") && root["assets"].is_array()) {
            const nlohmann::json* best_asset = nullptr;
            int best_score = -1;
            for (const auto& a : root["assets"]) {
                if (!a.is_object()) continue;
                const std::string name = TrimAscii(a.value("name", ""));
                const std::string dl = TrimAscii(a.value("browser_download_url", ""));
                if (name.empty() || dl.empty() || !IsTrustedGitHubUrl(dl)) continue;

                const std::string low_name = LowerAscii(name);
                if (low_name.size() < 4 || low_name.compare(low_name.size() - 4, 4, ".zip") != 0) {
                    continue;
                }
                int score = 1;
                if (low_name.find("win64") != std::string::npos || low_name.find("x64") != std::string::npos) {
                    score += 4;
                }
                if (low_name.find("hd2stratagemwheel") != std::string::npos) {
                    score += 8;
                }
                if (score > best_score) {
                    best_score = score;
                    best_asset = &a;
                }
            }
            if (best_asset) {
                out.asset_name = TrimAscii(best_asset->value("name", ""));
                out.download_url = TrimAscii(best_asset->value("browser_download_url", ""));
                if (best_asset->contains("size") && (*best_asset)["size"].is_number_unsigned()) {
                    out.asset_size = (*best_asset)["size"].get<uint64_t>();
                } else if (best_asset->contains("size") && (*best_asset)["size"].is_number_integer()) {
                    const int64_t sz = (*best_asset)["size"].get<int64_t>();
                    if (sz > 0) out.asset_size = static_cast<uint64_t>(sz);
                }
                if (best_asset->contains("digest") && (*best_asset)["digest"].is_string()) {
                    const std::string digest = LowerAscii(TrimAscii((*best_asset)["digest"].get<std::string>()));
                    if (digest.rfind("sha256:", 0) == 0) {
                        const std::string hex = digest.substr(7);
                        if (IsValidSha256Hex(hex)) {
                            out.sha256 = hex;
                        }
                    }
                }
            }
        }

        if (out.sha256.empty() && !out.body.empty()) {
            out.sha256 = ExtractSha256FromReleaseBody(out.body);
        }

        return true;
    } catch (const std::exception& ex) {
        err_out = std::string("GitHub release JSON parse error: ") + ex.what();
        return false;
    }
}

bool ComputeFileSha256Hex(const std::filesystem::path& path, std::string& hex_out, std::string& err_out) {
    hex_out.clear();
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        err_out = "Cannot open file for SHA-256 verification";
        return false;
    }

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    auto cleanup = [&]() {
        if (hash) BCryptDestroyHash(hash);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    };

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        err_out = "BCryptOpenAlgorithmProvider(SHA256) failed";
        cleanup();
        return false;
    }

    DWORD obj_len = 0;
    DWORD cb_data = 0;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len),
                          sizeof(obj_len), &cb_data, 0) < 0 || obj_len == 0) {
        err_out = "BCryptGetProperty(OBJECT_LENGTH) failed";
        cleanup();
        return false;
    }

    DWORD hash_len = 0;
    if (BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hash_len),
                          sizeof(hash_len), &cb_data, 0) < 0 || hash_len != 32) {
        err_out = "BCryptGetProperty(HASH_LENGTH) failed";
        cleanup();
        return false;
    }

    std::vector<UCHAR> hash_obj(obj_len);
    if (BCryptCreateHash(alg, &hash, hash_obj.data(), obj_len, nullptr, 0, 0) < 0) {
        err_out = "BCryptCreateHash failed";
        cleanup();
        return false;
    }

    std::vector<char> buf(64 * 1024);
    while (ifs) {
        ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = ifs.gcount();
        if (got > 0) {
            if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(buf.data()),
                               static_cast<ULONG>(got), 0) < 0) {
                err_out = "BCryptHashData failed";
                cleanup();
                return false;
            }
        }
    }
    if (ifs.bad()) {
        err_out = "Read error while hashing archive";
        cleanup();
        return false;
    }

    std::array<UCHAR, 32> digest{};
    if (BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) {
        err_out = "BCryptFinishHash failed";
        cleanup();
        return false;
    }
    cleanup();

    static constexpr char kHex[] = "0123456789abcdef";
    hex_out.reserve(64);
    for (UCHAR b : digest) {
        hex_out.push_back(kHex[(b >> 4) & 0xF]);
        hex_out.push_back(kHex[b & 0xF]);
    }
    return true;
}

bool ExtractZipSafely(const std::filesystem::path& zip_path,
                      const std::filesystem::path& dest_dir,
                      const std::atomic<bool>* cancel_flag,
                      std::string& err_out) {
    std::error_code ec;
    std::filesystem::create_directories(dest_dir, ec);
    if (ec) {
        err_out = "Failed to create extraction directory: " + ec.message();
        return false;
    }

    const auto helper_dir = dest_dir.parent_path();
    const auto plan_path = helper_dir / L"extract_plan.json";
    const auto script_path = helper_dir / L"extract_zip.ps1";

    nlohmann::json plan = {
        {"zip_path", WideToUtf8(zip_path.wstring())},
        {"dest_dir", WideToUtf8(dest_dir.wstring())},
    };
    if (!WriteUtf8File(plan_path, plan.dump(2), false, err_out)) {
        return false;
    }

    const std::string ps_script =
        "$ErrorActionPreference = 'Stop'\r\n"
        "Add-Type -AssemblyName System.IO.Compression.FileSystem\r\n"
        "$planPath = [System.IO.Path]::Combine($PSScriptRoot, 'extract_plan.json')\r\n"
        "$plan = [System.IO.File]::ReadAllText($planPath, [System.Text.Encoding]::UTF8) | ConvertFrom-Json\r\n"
        "$destRoot = [System.IO.Path]::GetFullPath($plan.dest_dir)\r\n"
        "$sep = [System.IO.Path]::DirectorySeparatorChar\r\n"
        "if ($destRoot.EndsWith($sep)) { $destRootWithSep = $destRoot } else { $destRootWithSep = $destRoot + $sep }\r\n"
        "[System.IO.Directory]::CreateDirectory($destRoot) | Out-Null\r\n"
        "$zip = [System.IO.Compression.ZipFile]::OpenRead($plan.zip_path)\r\n"
        "try {\r\n"
        "    if ($zip.Entries.Count -gt 2048) { throw 'Archive contains too many entries' }\r\n"
        "    [int64]$totalBytes = 0\r\n"
        "    foreach ($entry in $zip.Entries) {\r\n"
        "        $rel = $entry.FullName.Replace('/', '\\')\r\n"
        "        if ([string]::IsNullOrEmpty($rel)) { continue }\r\n"
        "        if ($rel.Contains(':')) { throw ('Unsafe zip entry path: ' + $entry.FullName) }\r\n"
        "        $target = [System.IO.Path]::GetFullPath([System.IO.Path]::Combine($destRoot, $rel))\r\n"
        "        if (-not $target.StartsWith($destRootWithSep, [System.StringComparison]::OrdinalIgnoreCase)) {\r\n"
        "            throw ('Unsafe zip entry path: ' + $entry.FullName)\r\n"
        "        }\r\n"
        "        if ($entry.FullName.EndsWith('/') -or $entry.FullName.EndsWith('\\')) {\r\n"
        "            [System.IO.Directory]::CreateDirectory($target) | Out-Null\r\n"
        "            continue\r\n"
        "        }\r\n"
        "        if ($entry.Length -lt 0 -or $entry.Length -gt 134217728) { throw ('Zip entry too large: ' + $entry.FullName) }\r\n"
        "        $totalBytes += [int64]$entry.Length\r\n"
        "        if ($totalBytes -gt 268435456) { throw 'Archive exceeds maximum uncompressed size limit' }\r\n"
        "        $parent = [System.IO.Path]::GetDirectoryName($target)\r\n"
        "        if (-not [string]::IsNullOrEmpty($parent)) {\r\n"
        "            [System.IO.Directory]::CreateDirectory($parent) | Out-Null\r\n"
        "        }\r\n"
        "        [System.IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $target, $true)\r\n"
        "    }\r\n"
        "} finally {\r\n"
        "    $zip.Dispose()\r\n"
        "}\r\n";

    if (!WriteUtf8File(script_path, ps_script, true, err_out)) {
        return false;
    }

    const bool ok = RunHiddenPowerShellScript(script_path, cancel_flag, 60000, err_out);
    std::filesystem::remove(script_path, ec);
    std::filesystem::remove(plan_path, ec);
    return ok;
}

bool LocateExtractedPayloadRoot(const std::filesystem::path& extract_dir,
                                std::filesystem::path& payload_root_out,
                                std::string& err_out) {
    payload_root_out.clear();
    std::error_code ec;
    if (!std::filesystem::exists(extract_dir, ec) || ec) {
        err_out = "Extracted directory does not exist";
        return false;
    }

    auto has_required_files = [&](const std::filesystem::path& dir) -> bool {
        std::error_code lec;
        return std::filesystem::is_regular_file(dir / L"HD2StratagemWheel.exe", lec) && !lec &&
               std::filesystem::is_regular_file(dir / L"ui" / L"index.html", lec) && !lec;
    };

    if (has_required_files(extract_dir)) {
        if (!ValidateExeHeader(extract_dir / L"HD2StratagemWheel.exe", err_out)) return false;
        payload_root_out = extract_dir;
        return true;
    }

    // Standard release zip nests everything inside a single top-level folder (e.g. HD2StratagemWheel/).
    std::vector<std::filesystem::path> subdirs;
    for (std::filesystem::directory_iterator it(extract_dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code dec;
        if (it->is_directory(dec) && !dec) {
            subdirs.push_back(it->path());
        }
    }
    for (const auto& sub : subdirs) {
        if (has_required_files(sub)) {
            if (!ValidateExeHeader(sub / L"HD2StratagemWheel.exe", err_out)) return false;
            payload_root_out = sub;
            return true;
        }
    }

    err_out = "Release archive does not contain HD2StratagemWheel.exe and ui/index.html";
    return false;
}

bool IsDirectoryWritable(const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || ec) return false;
    const auto probe = dir / (L".hd2_update_write_test_" + std::to_wstring(GetCurrentProcessId()) +
                              L"_" + std::to_wstring(GetTickCount64()) + L".tmp");
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(h);
    return true;
}

bool WriteApplyUpdateArtifacts(const std::filesystem::path& staging_dir,
                               const std::filesystem::path& payload_dir,
                               const std::filesystem::path& target_dir,
                               const std::filesystem::path& exe_path,
                               DWORD old_pid,
                               const std::string& new_version,
                               bool relaunch,
                               std::filesystem::path& script_path_out,
                               std::filesystem::path& plan_path_out,
                               std::string& err_out) {
    script_path_out = staging_dir / L"apply_update.ps1";
    plan_path_out = staging_dir / L"update_plan.json";

    nlohmann::json plan = {
        {"old_pid", static_cast<uint64_t>(old_pid)},
        {"payload_dir", WideToUtf8(payload_dir.wstring())},
        {"target_dir", WideToUtf8(target_dir.wstring())},
        {"exe_path", WideToUtf8(exe_path.wstring())},
        {"staging_dir", WideToUtf8(staging_dir.wstring())},
        {"new_version", new_version},
        {"relaunch", relaunch},
    };
    if (!WriteUtf8File(plan_path_out, plan.dump(2), false, err_out)) {
        return false;
    }

    const std::string apply_ps =
        "$ErrorActionPreference = 'Stop'\r\n"
        "$planPath = [System.IO.Path]::Combine($PSScriptRoot, 'update_plan.json')\r\n"
        "$plan = [System.IO.File]::ReadAllText($planPath, [System.Text.Encoding]::UTF8) | ConvertFrom-Json\r\n"
        "\r\n"
        "function Copy-WithRetry([string]$src, [string]$dst) {\r\n"
        "    $parent = [System.IO.Path]::GetDirectoryName($dst)\r\n"
        "    if (-not [string]::IsNullOrEmpty($parent)) {\r\n"
        "        [System.IO.Directory]::CreateDirectory($parent) | Out-Null\r\n"
        "    }\r\n"
        "    $tmp = $dst + '.hd2upd.tmp'\r\n"
        "    for ($attempt = 0; $attempt -lt 35; $attempt++) {\r\n"
        "        try {\r\n"
        "            if ([System.IO.File]::Exists($dst)) {\r\n"
        "                $attr = [System.IO.File]::GetAttributes($dst)\r\n"
        "                if (($attr -band [System.IO.FileAttributes]::ReadOnly) -ne 0) {\r\n"
        "                    [System.IO.File]::SetAttributes($dst, ($attr -band (-bnot [System.IO.FileAttributes]::ReadOnly)))\r\n"
        "                }\r\n"
        "            }\r\n"
        "            [System.IO.File]::Copy($src, $tmp, $true)\r\n"
        "            if ([System.IO.File]::Exists($dst)) {\r\n"
        "                try {\r\n"
        "                    [System.IO.File]::Replace($tmp, $dst, [NullString]::Value, $true)\r\n"
        "                } catch {\r\n"
        "                    [System.IO.File]::Copy($tmp, $dst, $true)\r\n"
        "                    [System.IO.File]::Delete($tmp)\r\n"
        "                }\r\n"
        "            } else {\r\n"
        "                [System.IO.File]::Move($tmp, $dst)\r\n"
        "            }\r\n"
        "            return\r\n"
        "        } catch {\r\n"
        "            if ([System.IO.File]::Exists($tmp)) {\r\n"
        "                try { [System.IO.File]::Delete($tmp) } catch {}\r\n"
        "            }\r\n"
        "            if ($attempt -eq 34) { throw }\r\n"
        "            Start-Sleep -Milliseconds 200\r\n"
        "        }\r\n"
        "    }\r\n"
        "}\r\n"
        "\r\n"
        "# Wait for the exiting HD2StratagemWheel process so its exe lock & single-instance mutex are released.\r\n"
        "if ($plan.old_pid -and [int]$plan.old_pid -gt 0) {\r\n"
        "    $pidToWait = [int]$plan.old_pid\r\n"
        "    for ($i = 0; $i -lt 200; $i++) {\r\n"
        "        $proc = Get-Process -Id $pidToWait -ErrorAction SilentlyContinue\r\n"
        "        if (-not $proc) { break }\r\n"
        "        Start-Sleep -Milliseconds 150\r\n"
        "    }\r\n"
        "    Start-Sleep -Milliseconds 250\r\n"
        "}\r\n"
        "\r\n"
        "$payloadFull = [System.IO.Path]::GetFullPath($plan.payload_dir).TrimEnd('\\', '/')\r\n"
        "$prefixLen = $payloadFull.Length + 1\r\n"
        "$backupDir = [System.IO.Path]::Combine($plan.staging_dir, 'backup')\r\n"
        "$applied = New-Object System.Collections.Generic.List[object]\r\n"
        "$files = [System.IO.Directory]::GetFiles($payloadFull, '*', [System.IO.SearchOption]::AllDirectories)\r\n"
        "\r\n"
        "try {\r\n"
        "    foreach ($srcFile in $files) {\r\n"
        "        $rel = $srcFile.Substring($prefixLen)\r\n"
        "        if ($rel.Equals('HD2StratagemWheel.exe', [System.StringComparison]::OrdinalIgnoreCase)) {\r\n"
        "            $dstFile = $plan.exe_path\r\n"
        "        } else {\r\n"
        "            $dstFile = [System.IO.Path]::Combine($plan.target_dir, $rel)\r\n"
        "        }\r\n"
        "        $bakFile = [System.IO.Path]::Combine($backupDir, $rel)\r\n"
        "        $existed = [System.IO.File]::Exists($dstFile)\r\n"
        "        if ($existed) {\r\n"
        "            $bakParent = [System.IO.Path]::GetDirectoryName($bakFile)\r\n"
        "            if (-not [string]::IsNullOrEmpty($bakParent)) {\r\n"
        "                [System.IO.Directory]::CreateDirectory($bakParent) | Out-Null\r\n"
        "            }\r\n"
        "            [System.IO.File]::Copy($dstFile, $bakFile, $true)\r\n"
        "        }\r\n"
        "        Copy-WithRetry $srcFile $dstFile\r\n"
        "        $applied.Add([PSCustomObject]@{ Dst = $dstFile; Bak = $bakFile; Existed = $existed })\r\n"
        "    }\r\n"
        "    $errLog = [System.IO.Path]::Combine($plan.target_dir, 'update_error.log')\r\n"
        "    if ([System.IO.File]::Exists($errLog)) {\r\n"
        "        try { [System.IO.File]::Delete($errLog) } catch {}\r\n"
        "    }\r\n"
        "    if ($plan.relaunch -and [System.IO.File]::Exists($plan.exe_path)) {\r\n"
        "        $argsList = @('--updated', [string]$plan.new_version)\r\n"
        "        Start-Process -FilePath $plan.exe_path -ArgumentList $argsList -WorkingDirectory $plan.target_dir\r\n"
        "    }\r\n"
        "    Start-Sleep -Milliseconds 600\r\n"
        "    try { Remove-Item -LiteralPath $plan.staging_dir -Recurse -Force -ErrorAction SilentlyContinue } catch {}\r\n"
        "    exit 0\r\n"
        "} catch {\r\n"
        "    $errMsg = $_.Exception.Message\r\n"
        "    for ($k = $applied.Count - 1; $k -ge 0; $k--) {\r\n"
        "        $item = $applied[$k]\r\n"
        "        try {\r\n"
        "            if ($item.Existed -and [System.IO.File]::Exists($item.Bak)) {\r\n"
        "                Copy-WithRetry $item.Bak $item.Dst\r\n"
        "            } elseif (-not $item.Existed -and [System.IO.File]::Exists($item.Dst)) {\r\n"
        "                [System.IO.File]::Delete($item.Dst)\r\n"
        "            }\r\n"
        "        } catch {}\r\n"
        "    }\r\n"
        "    try {\r\n"
        "        $errLog = [System.IO.Path]::Combine($plan.target_dir, 'update_error.log')\r\n"
        "        [System.IO.File]::WriteAllText($errLog, $errMsg, [System.Text.Encoding]::UTF8)\r\n"
        "    } catch {}\r\n"
        "    if ($plan.relaunch -and [System.IO.File]::Exists($plan.exe_path)) {\r\n"
        "        try { Start-Process -FilePath $plan.exe_path -ArgumentList @('--update-failed') -WorkingDirectory $plan.target_dir } catch {}\r\n"
        "    }\r\n"
        "    exit 1\r\n"
        "}\r\n";

    if (!WriteUtf8File(script_path_out, apply_ps, true, err_out)) {
        return false;
    }
    return true;
}

UpdateCheckResult CheckForUpdates(const std::string& current_version,
                                  const std::atomic<bool>* cancel_flag,
                                  const std::string& owner,
                                  const std::string& repo) {
    UpdateCheckResult res{};
    res.current_version = current_version;

    if (IsCancelled(cancel_flag)) {
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    std::string err;
    WinHttpHandle session = OpenUpdaterSession(err);
    if (!session.h) {
        res.error = err;
        return res;
    }

    const std::string api_url = "https://api.github.com/repos/" + owner + "/" + repo + "/releases/latest";
    const std::wstring api_headers =
        L"Accept: application/vnd.github+json\r\n"
        L"X-GitHub-Api-Version: 2022-11-28\r\n";

    std::string body;
    DWORD status = 0;
    std::string location;
    if (HttpGetToMemory(session.h, api_url, api_headers, true, cancel_flag, body, status, location, err)) {
        ReleaseInfo rel{};
        if (!ParseGitHubReleaseJson(body, rel, err)) {
            res.error = err;
            return res;
        }
        res.ok = true;
        res.release = std::move(rel);
        res.update_available = IsNewerVersion(current_version, res.release.tag_name);
        return res;
    }

    if (IsCancelled(cancel_flag)) {
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    // Fallback when api.github.com hits unauthenticated 60/hr IP rate limit (HTTP 403/429):
    // github.com/<owner>/<repo>/releases/latest issues a 302 redirect to /releases/tag/vX.Y.Z without API rate limits!
    if (status == 403 || status == 429) {
        const std::string web_latest_url = "https://github.com/" + owner + "/" + repo + "/releases/latest";
        std::string fb_body;
        DWORD fb_status = 0;
        std::string fb_loc;
        std::string fb_err;
        if (HttpGetToMemory(session.h, web_latest_url, L"", false, cancel_flag, fb_body, fb_status, fb_loc, fb_err) &&
            !fb_loc.empty()) {
            const std::string marker = "/releases/tag/";
            const size_t pos = fb_loc.find(marker);
            if (pos != std::string::npos) {
                size_t tag_start = pos + marker.size();
                size_t tag_end = fb_loc.find_first_of("/?#", tag_start);
                if (tag_end == std::string::npos) tag_end = fb_loc.size();
                const std::string tag = fb_loc.substr(tag_start, tag_end - tag_start);
                const SemVer sv = ParseSemVer(tag);
                if (sv.valid) {
                    ReleaseInfo rel{};
                    rel.tag_name = tag;
                    rel.version = sv.ToString();
                    rel.title = "HD2StratagemWheel " + tag;
                    rel.html_url = "https://github.com/" + owner + "/" + repo + "/releases/tag/" + tag;
                    rel.asset_name = "HD2StratagemWheel-" + tag + "-win64.zip";
                    rel.download_url = "https://github.com/" + owner + "/" + repo + "/releases/download/" +
                                       tag + "/" + rel.asset_name;
                    // Also fetch the published .sha256 sidecar so redirect-fallback updates remain SHA-256 verified.
                    rel.sha256 = FetchSha256Sidecar(session.h, rel.download_url, rel.asset_name, cancel_flag);
                    res.ok = true;
                    res.used_redirect_fallback = true;
                    res.release = std::move(rel);
                    res.update_available = IsNewerVersion(current_version, res.release.tag_name);
                    return res;
                }
            }
        }
    }

    res.error = err;
    return res;
}

UpdateStageResult DownloadAndStageUpdate(const ReleaseInfo& release,
                                         const std::filesystem::path& target_dir,
                                         const std::filesystem::path& exe_path,
                                         const StratagemDatabase* current_db,
                                         const std::atomic<bool>* cancel_flag,
                                         const UpdateProgressCallback& on_progress) {
    UpdateStageResult res{};
    res.new_version = !release.version.empty() ? release.version : release.tag_name;

    if (release.download_url.empty() || !IsTrustedGitHubUrl(release.download_url)) {
        res.error = "No valid GitHub release ZIP asset URL available";
        return res;
    }
    if (IsCancelled(cancel_flag)) {
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    std::error_code ec;
    const auto temp_base = std::filesystem::temp_directory_path(ec);
    if (ec || temp_base.empty()) {
        res.error = "Failed to locate Windows temp directory";
        return res;
    }

    const std::wstring dir_name = std::wstring(kStagingPrefix) +
                                  std::to_wstring(GetCurrentProcessId()) + L"_" +
                                  std::to_wstring(GetTickCount64());
    const auto staging_dir = temp_base / dir_name;
    std::filesystem::create_directories(staging_dir, ec);
    if (ec) {
        res.error = "Failed to create staging directory: " + ec.message();
        return res;
    }

    auto cleanup_on_fail = [&]() {
        std::error_code cec;
        std::filesystem::remove_all(staging_dir, cec);
    };

    std::string err;
    WinHttpHandle session = OpenUpdaterSession(err);
    if (!session.h) {
        cleanup_on_fail();
        res.error = err;
        return res;
    }

    const auto zip_path = staging_dir / L"update.zip";
    uint64_t written_bytes = 0;
    if (!HttpDownloadFile(session.h, release.download_url, zip_path, release.asset_size,
                          cancel_flag, on_progress, written_bytes, err)) {
        cleanup_on_fail();
        res.cancelled = IsCancelled(cancel_flag);
        res.error = err;
        return res;
    }

    if (IsCancelled(cancel_flag)) {
        cleanup_on_fail();
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    // Verify SHA-256 checksum (mandatory: fetch published .sha256 sidecar if absent from release metadata).
    if (on_progress) on_progress(UpdateStagePhase::Verifying, written_bytes, written_bytes);
    std::string expected_sha = LowerAscii(TrimAscii(release.sha256));
    if (expected_sha.empty()) {
        expected_sha = FetchSha256Sidecar(session.h, release.download_url, release.asset_name, cancel_flag);
    }
    if (expected_sha.size() != 64) {
        cleanup_on_fail();
        res.error = "Missing verified SHA-256 checksum for this release; please update manually from GitHub Releases";
        return res;
    }
    std::string actual_sha;
    if (!ComputeFileSha256Hex(zip_path, actual_sha, err)) {
        cleanup_on_fail();
        res.error = err;
        return res;
    }
    if (expected_sha != actual_sha) {
        cleanup_on_fail();
        res.error = "SHA-256 verification failed (expected " + expected_sha.substr(0, 12) +
                    "..., got " + actual_sha.substr(0, 12) + "...)";
        return res;
    }
    res.verified_sha256 = actual_sha;

    if (IsCancelled(cancel_flag)) {
        cleanup_on_fail();
        res.cancelled = true;
        res.error = "Cancelled";
        return res;
    }

    // Extract ZIP safely into staging/extracted
    if (on_progress) on_progress(UpdateStagePhase::Extracting, written_bytes, written_bytes);
    const auto extract_dir = staging_dir / L"extracted";
    if (!ExtractZipSafely(zip_path, extract_dir, cancel_flag, err)) {
        cleanup_on_fail();
        res.cancelled = IsCancelled(cancel_flag);
        res.error = err;
        return res;
    }

    // Remove the zip archive right after extraction to save disk space.
    std::filesystem::remove(zip_path, ec);

    std::filesystem::path payload_root;
    if (!LocateExtractedPayloadRoot(extract_dir, payload_root, err)) {
        cleanup_on_fail();
        res.error = err;
        return res;
    }

    // Preserve user custom / HUD-discovered stratagems when upgrading data/stratagems.json!
    if (on_progress) on_progress(UpdateStagePhase::Preparing, written_bytes, written_bytes);
    const auto staged_db_path = payload_root / L"data" / L"stratagems.json";
    if (current_db && std::filesystem::is_regular_file(staged_db_path, ec) && !ec) {
        StratagemDatabase staged_db;
        std::string db_err;
        if (staged_db.LoadFromFile(staged_db_path, db_err)) {
            staged_db.PreserveCustomEntriesFrom(*current_db);
            staged_db.SaveToFile(staged_db_path, db_err);
        }
    }

    std::filesystem::path script_path;
    std::filesystem::path plan_path;
    if (!WriteApplyUpdateArtifacts(staging_dir, payload_root, target_dir, exe_path,
                                   GetCurrentProcessId(), res.new_version, true,
                                   script_path, plan_path, err)) {
        cleanup_on_fail();
        res.error = err;
        return res;
    }

    res.ok = true;
    res.staging_dir = staging_dir;
    res.payload_dir = payload_root;
    res.script_path = script_path;
    res.plan_path = plan_path;
    return res;
}

LaunchUpdaterResult LaunchStagedUpdater(const UpdateStageResult& staged,
                                        const std::filesystem::path& target_dir,
                                        HWND parent_hwnd) {
    LaunchUpdaterResult res{};
    if (!staged.ok || staged.script_path.empty()) {
        res.error = "No staged update available";
        return res;
    }

    const std::wstring ps_exe = GetPowerShellExePath();
    const std::wstring params =
        L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" +
        staged.script_path.wstring() + L"\"";

    if (IsDirectoryWritable(target_dir)) {
        std::wstring cmd = L"\"" + ps_exe + L"\" " + params;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
                            nullptr, nullptr, &si, &pi)) {
            res.error = "CreateProcessW for updater helper failed, gle=" + std::to_string(GetLastError());
            return res;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        res.ok = true;
        return res;
    }

    // Target directory requires Administrator permission (e.g. Program Files): request UAC elevation.
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC;
    sei.hwnd = parent_hwnd;
    sei.lpVerb = L"runas";
    sei.lpFile = ps_exe.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        const DWORD gle = GetLastError();
        if (gle == ERROR_CANCELLED) {
            res.user_cancelled_uac = true;
            res.error = "Administrator permission prompt was cancelled";
        } else {
            res.error = "ShellExecuteExW(runas) failed, gle=" + std::to_string(gle);
        }
        return res;
    }
    res.ok = true;
    res.used_elevation = true;
    return res;
}

void CleanupStaleUpdateStagingDirs() {
    std::error_code ec;
    const auto temp_base = std::filesystem::temp_directory_path(ec);
    if (ec || temp_base.empty()) return;

    const auto now = std::filesystem::file_time_type::clock::now();
    const std::wstring prefix(kStagingPrefix);
    for (std::filesystem::directory_iterator it(temp_base, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code dec;
        if (!it->is_directory(dec) || dec) continue;
        const std::wstring name = it->path().filename().wstring();
        if (name.rfind(prefix, 0) != 0) continue;

        // Avoid deleting an active sibling updater; remove dirs older than 5 minutes.
        const auto mtime = it->last_write_time(dec);
        if (dec || (now - mtime) > std::chrono::minutes(5)) {
            std::filesystem::remove_all(it->path(), dec);
        }
    }
}

}  // namespace hd2
