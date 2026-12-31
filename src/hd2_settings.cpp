#include "hd2_settings.hpp"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace hd2 {

namespace {

std::string_view TrimSv(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

std::string_view StripUtf8Bom(std::string_view s) {
    if (s.size() >= 3 &&
        static_cast<unsigned char>(s[0]) == 0xEF &&
        static_cast<unsigned char>(s[1]) == 0xBB &&
        static_cast<unsigned char>(s[2]) == 0xBF) {
        s.remove_prefix(3);
    }
    return s;
}

std::string_view StripLineComment(std::string_view line) {
    const size_t cpos = line.find("//");
    if (cpos != std::string_view::npos) {
        line = line.substr(0, cpos);
    }
    return TrimSv(line);
}

std::string_view StripQuotes(std::string_view s) {
    s = TrimSv(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s.remove_prefix(1);
        s.remove_suffix(1);
    }
    return s;
}

std::string_view StripTrailingComma(std::string_view s) {
    s = TrimSv(s);
    while (!s.empty() && s.back() == ',') {
        s.remove_suffix(1);
        s = TrimSv(s);
    }
    return s;
}

std::string ToAsciiLower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    }
    return out;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

std::wstring ToLowerWide(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

bool ParseBoolSv(std::string_view v, bool& out) {
    v = StripTrailingComma(v);
    if (v == "true") {
        out = true;
        return true;
    }
    if (v == "false") {
        out = false;
        return true;
    }
    return false;
}

bool ParseIntSv(std::string_view v, int& out) {
    v = StripTrailingComma(v);
    if (v.empty()) return false;
    int val = 0;
    const auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), val);
    if (ec != std::errc{} || ptr != v.data() + v.size()) return false;
    out = val;
    return true;
}

bool ParseUint64Sv(std::string_view v, uint64_t& out) {
    v = TrimSv(v);
    if (v.empty()) return false;
    uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), val);
    if (ec != std::errc{} || ptr != v.data() + v.size()) return false;
    out = val;
    return true;
}

bool ParseFloatSv(std::string_view v, float& out) {
    v = StripTrailingComma(v);
    if (v.empty()) return false;
    float val = 0.0f;
    const auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), val);
    if (ec != std::errc{} || ptr != v.data() + v.size() || !std::isfinite(val)) return false;
    out = val;
    return true;
}

void ParseResolutionTokens(std::string_view sv, int& res_idx, Hd2UserSettings& cfg) {
    size_t i = 0;
    while (i < sv.size() && res_idx < 2) {
        while (i < sv.size() && (sv[i] == ' ' || sv[i] == '\t' || sv[i] == ',')) ++i;
        if (i >= sv.size()) break;
        size_t j = i;
        while (j < sv.size() && sv[j] != ' ' && sv[j] != '\t' && sv[j] != ',') ++j;
        int val = 0;
        if (ParseIntSv(sv.substr(i, j - i), val) && val > 0 && val <= 32768) {
            if (res_idx == 0) cfg.screen_w = val;
            else if (res_idx == 1) cfg.screen_h = val;
            ++res_idx;
        }
        i = j;
    }
}

std::filesystem::path GetHd2AppDataDir() {
    PWSTR appdata = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata);
    if (SUCCEEDED(hr) && appdata != nullptr) {
        std::filesystem::path p = std::filesystem::path(appdata) / L"Arrowhead" / L"Helldivers2";
        CoTaskMemFree(appdata);
        return p;
    }
    if (appdata != nullptr) {
        CoTaskMemFree(appdata);
    }

    wchar_t env_buf[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"APPDATA", env_buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::filesystem::path(env_buf) / L"Arrowhead" / L"Helldivers2";
    }
    return {};
}

bool ReadRegistryPath(HKEY root, const wchar_t* subkey, const wchar_t* value_name, std::filesystem::path& out_path) {
    out_path.clear();
    DWORD size_bytes = 0;
    const LONG q1 = RegGetValueW(root, subkey, value_name,
                                 RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                                 nullptr, nullptr, &size_bytes);
    if (q1 != ERROR_SUCCESS || size_bytes < sizeof(wchar_t) || size_bytes > 65536u) {
        return false;
    }
    std::wstring buf(size_bytes / sizeof(wchar_t) + 1u, L'\0');
    DWORD buf_bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    const LONG q2 = RegGetValueW(root, subkey, value_name,
                                 RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                                 nullptr, buf.data(), &buf_bytes);
    if (q2 != ERROR_SUCCESS) return false;
    const size_t nul = buf.find(L'\0');
    if (nul != std::wstring::npos) buf.resize(nul);
    if (buf.empty()) return false;
    for (wchar_t& ch : buf) {
        if (ch == L'/') ch = L'\\';
    }
    while (buf.size() > 3 && buf.back() == L'\\') {
        buf.pop_back();
    }
    out_path = std::filesystem::path(buf);
    return !out_path.empty();
}

std::vector<std::filesystem::path> GetSteamInstallRoots() {
    std::vector<std::filesystem::path> roots;
    std::vector<std::wstring> seen_lower;

    auto add_if_new = [&](const std::filesystem::path& p) {
        if (p.empty()) return;
        std::wstring norm = p.wstring();
        for (wchar_t& ch : norm) {
            if (ch == L'/') ch = L'\\';
        }
        while (norm.size() > 3 && norm.back() == L'\\') norm.pop_back();
        const std::wstring low = ToLowerWide(norm);
        if (std::find(seen_lower.begin(), seen_lower.end(), low) != seen_lower.end()) return;
        std::error_code ec;
        if (!std::filesystem::is_directory(norm, ec) || ec) return;
        seen_lower.push_back(low);
        roots.emplace_back(norm);
    };

    std::filesystem::path reg_p;
    if (ReadRegistryPath(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", reg_p)) {
        add_if_new(reg_p);
    }
    if (ReadRegistryPath(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath", reg_p)) {
        add_if_new(reg_p);
    }
    if (ReadRegistryPath(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath", reg_p)) {
        add_if_new(reg_p);
    }
    add_if_new(L"C:\\Program Files (x86)\\Steam");
    add_if_new(L"C:\\Program Files\\Steam");
    return roots;
}

bool ReadConfigTextBounded(const std::filesystem::path& path, std::string& out_content) {
    out_content.clear();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return false;
    }
    constexpr size_t kMaxConfigBytes = 2u * 1024u * 1024u;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return false;
    }
    char chunk[8192];
    while (ifs && out_content.size() < kMaxConfigBytes) {
        const size_t remain = kMaxConfigBytes - out_content.size();
        const std::streamsize to_read = static_cast<std::streamsize>(std::min(remain, sizeof(chunk)));
        ifs.read(chunk, to_read);
        const std::streamsize got = ifs.gcount();
        if (got <= 0) break;
        out_content.append(chunk, static_cast<size_t>(got));
    }
    return !out_content.empty();
}

bool IsSaveUserSettingsFilename(const std::wstring& filename) {
    const std::wstring lower = ToLowerWide(filename);
    constexpr std::wstring_view kExact = L"user_settings.config";
    constexpr std::wstring_view kSuffix = L"_user_settings.config";
    if (lower == kExact) return true;
    return lower.size() > kSuffix.size() &&
           lower.compare(lower.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0;
}

bool IsSaveInputSettingsFilename(const std::wstring& filename) {
    const std::wstring lower = ToLowerWide(filename);
    constexpr std::wstring_view kExact = L"input_settings.config";
    constexpr std::wstring_view kSuffix = L"_input_settings.config";
    if (lower == kExact) return true;
    return lower.size() > kSuffix.size() &&
           lower.compare(lower.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0;
}

Hd2UserSettings ParseHd2UserSettingsContentEx(std::string_view content, bool* out_saw_hud_scale) {
    content = StripUtf8Bom(content);
    Hd2UserSettings cfg{};
    cfg.found = !content.empty();

    size_t pos = 0;
    bool in_screen_res = false;
    bool saw_hud_scale = false;
    bool saw_ui_scale = false;
    int res_idx = 0;

    while (pos < content.size()) {
        size_t end = content.find('\n', pos);
        if (end == std::string_view::npos) end = content.size();
        const std::string_view line = StripLineComment(content.substr(pos, end - pos));
        pos = (end < content.size()) ? (end + 1) : content.size();

        if (line.empty()) continue;

        if (in_screen_res) {
            const size_t close_pos = line.find(']');
            if (close_pos != std::string_view::npos) {
                if (close_pos > 0) {
                    ParseResolutionTokens(line.substr(0, close_pos), res_idx, cfg);
                }
                in_screen_res = false;
                continue;
            }
            ParseResolutionTokens(line, res_idx, cfg);
            continue;
        }

        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;

        const std::string_view key = StripQuotes(line.substr(0, eq));
        const std::string_view val = TrimSv(line.substr(eq + 1));

        if (key == "screen_resolution" && !val.empty() && val.front() == '[') {
            res_idx = 0;
            const std::string_view after_open = val.substr(1);
            const size_t close_pos = after_open.find(']');
            if (close_pos != std::string_view::npos) {
                ParseResolutionTokens(after_open.substr(0, close_pos), res_idx, cfg);
                in_screen_res = false;
            } else {
                if (!after_open.empty()) {
                    ParseResolutionTokens(after_open, res_idx, cfg);
                }
                in_screen_res = true;
            }
        } else if (key == "borderless_fullscreen") {
            bool b = false;
            if (ParseBoolSv(val, b)) cfg.borderless_fullscreen = b;
        } else if (key == "fullscreen") {
            bool b = false;
            if (ParseBoolSv(val, b)) cfg.fullscreen = b;
        } else if (key == "hdr_enabled") {
            bool b = false;
            if (ParseBoolSv(val, b)) cfg.hdr_enabled = b;
        } else if (key == "ui_brightness") {
            float f = 0.0f;
            if (ParseFloatSv(val, f)) cfg.ui_brightness = f;
        } else if (key == "hud_scale") {
            float f = 1.0f;
            if (ParseFloatSv(val, f) && f > 0.1f && f <= 4.0f) {
                cfg.hud_scale = f;
                saw_hud_scale = true;
            }
        } else if (key == "ui_scale" && !saw_hud_scale) {
            float f = 1.0f;
            if (ParseFloatSv(val, f) && f > 0.1f && f <= 4.0f) {
                cfg.hud_scale = f;
                saw_ui_scale = true;
            }
        }
    }

    if (out_saw_hud_scale) {
        *out_saw_hud_scale = saw_hud_scale || saw_ui_scale;
    }
    return cfg;
}

// ============================================================================
// Stingray SJSON lexer & input_settings.config parser
// ============================================================================

enum class SjsonTokKind : uint8_t {
    Eof = 0,
    LBrace,
    RBrace,
    LBracket,
    RBracket,
    Assign,  // '=' or ':'
    Comma,
    String,
    Atom,
};

struct SjsonTok {
    SjsonTokKind kind = SjsonTokKind::Eof;
    std::string text;
};

class SjsonLexer {
public:
    explicit SjsonLexer(std::string_view src) : src_(StripUtf8Bom(src)) {}

    SjsonTok Peek() {
        if (!has_peek_) {
            peek_ = ReadNext();
            has_peek_ = true;
        }
        return peek_;
    }

    SjsonTok Next() {
        if (has_peek_) {
            has_peek_ = false;
            return std::move(peek_);
        }
        return ReadNext();
    }

private:
    void SkipWsAndComments() {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
                continue;
            }
            if (c == '/' && pos_ + 1 < src_.size()) {
                if (src_[pos_ + 1] == '/') {
                    pos_ += 2;
                    while (pos_ < src_.size() && src_[pos_] != '\n') ++pos_;
                    continue;
                }
                if (src_[pos_ + 1] == '*') {
                    pos_ += 2;
                    while (pos_ + 1 < src_.size() && !(src_[pos_] == '*' && src_[pos_ + 1] == '/')) {
                        ++pos_;
                    }
                    if (pos_ + 1 < src_.size()) pos_ += 2;
                    else pos_ = src_.size();
                    continue;
                }
            }
            break;
        }
    }

    SjsonTok ReadNext() {
        SkipWsAndComments();
        if (pos_ >= src_.size()) return SjsonTok{SjsonTokKind::Eof, {}};

        const char c = src_[pos_];
        switch (c) {
            case '{': ++pos_; return SjsonTok{SjsonTokKind::LBrace, "{"};
            case '}': ++pos_; return SjsonTok{SjsonTokKind::RBrace, "}"};
            case '[': ++pos_; return SjsonTok{SjsonTokKind::LBracket, "["};
            case ']': ++pos_; return SjsonTok{SjsonTokKind::RBracket, "]"};
            case '=':
            case ':': ++pos_; return SjsonTok{SjsonTokKind::Assign, "="};
            case ',': ++pos_; return SjsonTok{SjsonTokKind::Comma, ","};
            case '"': {
                ++pos_;
                std::string val;
                while (pos_ < src_.size()) {
                    const char ch = src_[pos_++];
                    if (ch == '"') break;
                    if (ch == '\\' && pos_ < src_.size()) {
                        const char esc = src_[pos_++];
                        switch (esc) {
                            case 'n': val.push_back('\n'); break;
                            case 'r': val.push_back('\r'); break;
                            case 't': val.push_back('\t'); break;
                            case '"': val.push_back('"'); break;
                            case '\\': val.push_back('\\'); break;
                            default: val.push_back(esc); break;
                        }
                    } else {
                        val.push_back(ch);
                    }
                }
                return SjsonTok{SjsonTokKind::String, std::move(val)};
            }
            default: {
                const size_t start = pos_;
                while (pos_ < src_.size()) {
                    const char ch = src_[pos_];
                    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' ||
                        ch == '{' || ch == '}' || ch == '[' || ch == ']' ||
                        ch == '=' || ch == ':' || ch == ',' || ch == '"') {
                        break;
                    }
                    if (ch == '/' && pos_ + 1 < src_.size() &&
                        (src_[pos_ + 1] == '/' || src_[pos_ + 1] == '*')) {
                        break;
                    }
                    ++pos_;
                }
                return SjsonTok{SjsonTokKind::Atom, std::string(src_.substr(start, pos_ - start))};
            }
        }
    }

    std::string_view src_;
    size_t pos_ = 0;
    bool has_peek_ = false;
    SjsonTok peek_{};
};

void SkipSjsonValue(SjsonLexer& lex, int depth = 0) {
    if (depth > 32) return;
    const SjsonTok tok = lex.Next();
    if (tok.kind == SjsonTokKind::LBrace) {
        while (true) {
            const SjsonTok pk = lex.Peek();
            if (pk.kind == SjsonTokKind::Eof) return;
            if (pk.kind == SjsonTokKind::RBrace) {
                lex.Next();
                return;
            }
            if (pk.kind == SjsonTokKind::Comma) {
                lex.Next();
                continue;
            }
            if (pk.kind == SjsonTokKind::String || pk.kind == SjsonTokKind::Atom) {
                lex.Next();
                if (lex.Peek().kind == SjsonTokKind::Assign) lex.Next();
                SkipSjsonValue(lex, depth + 1);
            } else {
                lex.Next();
            }
        }
    } else if (tok.kind == SjsonTokKind::LBracket) {
        while (true) {
            const SjsonTok pk = lex.Peek();
            if (pk.kind == SjsonTokKind::Eof) return;
            if (pk.kind == SjsonTokKind::RBracket) {
                lex.Next();
                return;
            }
            if (pk.kind == SjsonTokKind::Comma) {
                lex.Next();
                continue;
            }
            SkipSjsonValue(lex, depth + 1);
        }
    }
}

struct RawInputBinding {
    std::string device_type;
    std::string input_type;
    std::string input;
    std::string trigger;
    int fixed_layout_id = -1;
};

RawInputBinding ParseBindingObject(SjsonLexer& lex) {
    RawInputBinding b{};
    if (lex.Peek().kind != SjsonTokKind::LBrace) {
        SkipSjsonValue(lex);
        return b;
    }
    lex.Next();  // consume '{'
    while (true) {
        const SjsonTok pk = lex.Peek();
        if (pk.kind == SjsonTokKind::Eof) break;
        if (pk.kind == SjsonTokKind::RBrace) {
            lex.Next();
            break;
        }
        if (pk.kind == SjsonTokKind::Comma) {
            lex.Next();
            continue;
        }
        if (pk.kind != SjsonTokKind::String && pk.kind != SjsonTokKind::Atom) {
            lex.Next();
            continue;
        }
        const SjsonTok key = lex.Next();
        if (lex.Peek().kind == SjsonTokKind::Assign) lex.Next();

        const SjsonTok val_pk = lex.Peek();
        if (val_pk.kind == SjsonTokKind::String || val_pk.kind == SjsonTokKind::Atom) {
            const SjsonTok val = lex.Next();
            if (EqualsIgnoreCase(key.text, "device_type")) {
                b.device_type = val.text;
            } else if (EqualsIgnoreCase(key.text, "input_type")) {
                b.input_type = val.text;
            } else if (EqualsIgnoreCase(key.text, "input")) {
                b.input = val.text;
            } else if (EqualsIgnoreCase(key.text, "trigger")) {
                b.trigger = val.text;
            } else if (EqualsIgnoreCase(key.text, "fixed_layout_id")) {
                int flid = -1;
                if (ParseIntSv(val.text, flid)) b.fixed_layout_id = flid;
            }
        } else {
            SkipSjsonValue(lex, 1);
        }
    }
    return b;
}

std::vector<RawInputBinding> ParseBindingArray(SjsonLexer& lex) {
    std::vector<RawInputBinding> out;
    if (lex.Peek().kind != SjsonTokKind::LBracket) {
        SkipSjsonValue(lex);
        return out;
    }
    lex.Next();  // consume '['
    while (true) {
        const SjsonTok pk = lex.Peek();
        if (pk.kind == SjsonTokKind::Eof) break;
        if (pk.kind == SjsonTokKind::RBracket) {
            lex.Next();
            break;
        }
        if (pk.kind == SjsonTokKind::Comma) {
            lex.Next();
            continue;
        }
        if (pk.kind == SjsonTokKind::LBrace) {
            out.push_back(ParseBindingObject(lex));
        } else {
            SkipSjsonValue(lex, 1);
        }
    }
    return out;
}

bool IsValidKeyboardBindVk(UINT vk) noexcept {
    if (vk == 0 || vk > 0xFE) return false;
    switch (vk) {
        case VK_LBUTTON:
        case VK_RBUTTON:
        case VK_CANCEL:
        case VK_MBUTTON:
        case VK_XBUTTON1:
        case VK_XBUTTON2:
        case VK_LWIN:
        case VK_RWIN:
        case VK_APPS:
        case VK_SLEEP:
        case VK_PAUSE:
        case VK_SNAPSHOT:
            return false;
        default:
            return true;
    }
}

bool IsValidOpenKeyVk(UINT vk) noexcept {
    if (vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2) return true;
    return IsValidKeyboardBindVk(vk);
}

std::string NormalizeKeyToken(std::string_view raw) {
    std::string s = ToAsciiLower(TrimSv(raw));
    // Replace '_' with space everywhere; replace '-' with space only between alphanumeric chars
    // so standalone "-" and "numpad -" stay intact.
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '_') {
            s[i] = ' ';
        } else if (s[i] == '-' && i > 0 && i + 1 < s.size()) {
            const bool prev_alnum = (s[i - 1] >= 'a' && s[i - 1] <= 'z') || (s[i - 1] >= '0' && s[i - 1] <= '9');
            const bool next_alnum = (s[i + 1] >= 'a' && s[i + 1] <= 'z') || (s[i + 1] >= '0' && s[i + 1] <= '9');
            if (prev_alnum && next_alnum) {
                s[i] = ' ';
            }
        }
    }
    std::string collapsed;
    collapsed.reserve(s.size());
    bool prev_space = false;
    for (char ch : s) {
        if (ch == ' ' || ch == '\t') {
            if (!prev_space && !collapsed.empty()) {
                collapsed.push_back(' ');
                prev_space = true;
            }
        } else {
            collapsed.push_back(ch);
            prev_space = false;
        }
    }
    while (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
    return collapsed;
}

UINT MapHd2KeyboardInputToVk(std::string_view input, int fixed_layout_id) {
    const std::string k = NormalizeKeyToken(input);

    // Single ASCII letter or digit
    if (k.size() == 1) {
        const char ch = k[0];
        if (ch >= 'a' && ch <= 'z') return static_cast<UINT>('A' + (ch - 'a'));
        if (ch >= '0' && ch <= '9') return static_cast<UINT>(ch);
        switch (ch) {
            case ';': return VK_OEM_1;
            case '=': return VK_OEM_PLUS;
            case ',': return VK_OEM_COMMA;
            case '-': return VK_OEM_MINUS;
            case '.': return VK_OEM_PERIOD;
            case '/': return VK_OEM_2;
            case '`':
            case '~': return VK_OEM_3;
            case '[': return VK_OEM_4;
            case '\\': return VK_OEM_5;
            case ']': return VK_OEM_6;
            case '\'': return VK_OEM_7;
            default: break;
        }
    }

    // Function keys F1..F24
    if (k.size() >= 2 && k.size() <= 3 && k[0] == 'f') {
        int fn = 0;
        if (ParseIntSv(std::string_view(k).substr(1), fn) && fn >= 1 && fn <= 24) {
            return static_cast<UINT>(VK_F1 + (fn - 1));
        }
    }

    // Arrows
    if (k == "up" || k == "up arrow" || k == "arrow up" || k == "uparrow") return VK_UP;
    if (k == "down" || k == "down arrow" || k == "arrow down" || k == "downarrow") return VK_DOWN;
    if (k == "left" || k == "left arrow" || k == "arrow left" || k == "leftarrow") return VK_LEFT;
    if (k == "right" || k == "right arrow" || k == "arrow right" || k == "rightarrow") return VK_RIGHT;

    // Modifiers
    if (k == "left ctrl" || k == "lctrl" || k == "left control" || k == "lcontrol" ||
        k == "ctrl" || k == "control") {
        return VK_LCONTROL;
    }
    if (k == "right ctrl" || k == "rctrl" || k == "right control" || k == "rcontrol") {
        return VK_RCONTROL;
    }
    if (k == "left shift" || k == "lshift" || k == "shift") return VK_LSHIFT;
    if (k == "right shift" || k == "rshift") return VK_RSHIFT;
    if (k == "left alt" || k == "lalt" || k == "left menu" || k == "alt") return VK_LMENU;
    if (k == "right alt" || k == "ralt" || k == "right menu" || k == "alt gr" || k == "altgr") {
        return VK_RMENU;
    }

    // Standard control & navigation keys
    if (k == "space" || k == "spacebar") return VK_SPACE;
    if (k == "tab") return VK_TAB;
    if (k == "caps lock" || k == "capslock" || k == "caps") return VK_CAPITAL;
    if (k == "enter" || k == "return" || k == "numpad enter" || k == "num enter" || k == "numenter") {
        return VK_RETURN;
    }
    if (k == "backspace" || k == "back") return VK_BACK;
    if (k == "escape" || k == "esc") return VK_ESCAPE;
    if (k == "insert" || k == "ins") return VK_INSERT;
    if (k == "delete" || k == "del") return VK_DELETE;
    if (k == "home") return VK_HOME;
    if (k == "end") return VK_END;
    if (k == "page up" || k == "pageup" || k == "pgup" || k == "prior") return VK_PRIOR;
    if (k == "page down" || k == "pagedown" || k == "pgdn" || k == "next") return VK_NEXT;
    if (k == "num lock" || k == "numlock") return VK_NUMLOCK;
    if (k == "scroll lock" || k == "scrolllock") return VK_SCROLL;

    // Numpad digits & operators (real HD2 config uses "numpad 0".."numpad 9")
    auto parse_numpad_suffix = [](std::string_view suffix) -> UINT {
        suffix = TrimSv(suffix);
        if (suffix.size() == 1 && suffix[0] >= '0' && suffix[0] <= '9') {
            return static_cast<UINT>(VK_NUMPAD0 + (suffix[0] - '0'));
        }
        if (suffix == "*" || suffix == "multiply" || suffix == "mul") return VK_MULTIPLY;
        if (suffix == "+" || suffix == "add" || suffix == "plus") return VK_ADD;
        if (suffix == "-" || suffix == "subtract" || suffix == "minus" || suffix == "sub") return VK_SUBTRACT;
        if (suffix == "." || suffix == "decimal" || suffix == "period" || suffix == "dot") return VK_DECIMAL;
        if (suffix == "/" || suffix == "divide" || suffix == "div") return VK_DIVIDE;
        if (suffix == "enter" || suffix == "return") return VK_RETURN;
        return 0;
    };
    if (k.rfind("numpad", 0) == 0) {
        if (const UINT vk = parse_numpad_suffix(std::string_view(k).substr(6)); vk != 0) return vk;
    } else if (k.rfind("num ", 0) == 0) {
        if (const UINT vk = parse_numpad_suffix(std::string_view(k).substr(4)); vk != 0) return vk;
    } else if (k.size() == 4 && k.rfind("num", 0) == 0 && k[3] >= '0' && k[3] <= '9') {
        return static_cast<UINT>(VK_NUMPAD0 + (k[3] - '0'));
    } else if (k.rfind("kp ", 0) == 0) {
        if (const UINT vk = parse_numpad_suffix(std::string_view(k).substr(3)); vk != 0) return vk;
    }

    // Named OEM punctuation
    if (k == "semicolon") return VK_OEM_1;
    if (k == "equals" || k == "equal" || k == "plus") return VK_OEM_PLUS;
    if (k == "comma") return VK_OEM_COMMA;
    if (k == "minus" || k == "hyphen") return VK_OEM_MINUS;
    if (k == "period" || k == "dot") return VK_OEM_PERIOD;
    if (k == "slash" || k == "forward slash") return VK_OEM_2;
    if (k == "grave" || k == "tilde" || k == "backquote" || k == "oem 3" || k == "console") return VK_OEM_3;
    if (k == "left bracket" || k == "lbracket" || k == "open bracket") return VK_OEM_4;
    if (k == "backslash") return VK_OEM_5;
    if (k == "right bracket" || k == "rbracket" || k == "close bracket") return VK_OEM_6;
    if (k == "apostrophe" || k == "quote" || k == "single quote") return VK_OEM_7;

    // Fallback to PS/2 Set 1 scan code (fixed_layout_id) for localized layouts (AZERTY/QWERTZ/etc.)
    if (fixed_layout_id > 0 && fixed_layout_id < 128) {
        const UINT mapped = MapVirtualKeyW(static_cast<UINT>(fixed_layout_id), MAPVK_VSC_TO_VK_EX);
        if (IsValidKeyboardBindVk(mapped)) {
            return mapped;
        }
    }
    return 0;
}

UINT MapHd2MouseInputToVk(std::string_view input) {
    const std::string k = NormalizeKeyToken(input);
    if (k == "mousebuttonmiddle" || k == "mouse middle" || k == "mousemiddle" ||
        k == "mousebutton3" || k == "mouse 3" || k == "mouse3" || k == "middle") {
        return VK_MBUTTON;
    }
    if (k == "mousebutton4" || k == "mouse 4" || k == "mouse4" ||
        k == "mousex1" || k == "xbutton1" || k == "extra 1" || k == "mouse extra 1") {
        return VK_XBUTTON1;
    }
    if (k == "mousebutton5" || k == "mouse 5" || k == "mouse5" ||
        k == "mousex2" || k == "xbutton2" || k == "extra 2" || k == "mouse extra 2") {
        return VK_XBUTTON2;
    }
    return 0;
}

GamepadButton MapHd2GamepadInputToButton(std::string_view input) {
    const std::string k = NormalizeKeyToken(input);
    if (k == "xboxleftshoulder" || k == "l1" || k == "leftshoulder" || k == "lb") return GamepadButton::LB;
    if (k == "xboxrightshoulder" || k == "r1" || k == "rightshoulder" || k == "rb") return GamepadButton::RB;
    if (k == "xboxlefttrigger" || k == "l2" || k == "lefttrigger" || k == "lt") return GamepadButton::LT;
    if (k == "xboxrighttrigger" || k == "r2" || k == "righttrigger" || k == "rt") return GamepadButton::RT;
    if (k == "xboxback" || k == "select" || k == "share" || k == "touchpad" || k == "view") return GamepadButton::Back;
    if (k == "xboxstart" || k == "options" || k == "menu") return GamepadButton::Start;
    if (k == "xboxleftthumb" || k == "l3" || k == "leftthumb") return GamepadButton::LS;
    if (k == "xboxrightthumb" || k == "r3" || k == "rightthumb") return GamepadButton::RS;
    if (k == "xboxa" || k == "cross") return GamepadButton::A;
    if (k == "xboxb" || k == "circle") return GamepadButton::B;
    if (k == "xboxx" || k == "square") return GamepadButton::X;
    if (k == "xboxy" || k == "triangle") return GamepadButton::Y;
    if (k == "xboxup" || k == "dup") return GamepadButton::DpadUp;
    if (k == "xboxdown" || k == "ddown") return GamepadButton::DpadDown;
    if (k == "xboxleft" || k == "dleft") return GamepadButton::DpadLeft;
    if (k == "xboxright" || k == "dright") return GamepadButton::DpadRight;
    return GamepadButton::None;
}

OpenKeyBehavior MapHd2TriggerToBehavior(std::string_view trigger) {
    const std::string t = NormalizeKeyToken(trigger);
    if (t == "press" || t == "pressed" || t == "tap" || t == "tapped" ||
        t == "toggle" || t == "doubletap" || t == "double tap" ||
        t == "longpress" || t == "long press") {
        return OpenKeyBehavior::Toggle;
    }
    return OpenKeyBehavior::Hold;
}

bool IsStratagemOpenActionName(std::string_view section, std::string_view action) {
    if (EqualsIgnoreCase(section, "Stratagem")) {
        return EqualsIgnoreCase(action, "Start") ||
               EqualsIgnoreCase(action, "Open") ||
               EqualsIgnoreCase(action, "OpenStratagemList") ||
               EqualsIgnoreCase(action, "OpenStratagemMenu") ||
               EqualsIgnoreCase(action, "OpenStratagem") ||
               EqualsIgnoreCase(action, "StratagemOpen") ||
               EqualsIgnoreCase(action, "StratagemMenu") ||
               EqualsIgnoreCase(action, "StratagemList") ||
               EqualsIgnoreCase(action, "Activate") ||
               EqualsIgnoreCase(action, "Toggle");
    }
    if (EqualsIgnoreCase(section, "Avatar")) {
        return EqualsIgnoreCase(action, "OpenStratagemList") ||
               EqualsIgnoreCase(action, "OpenStratagemMenu") ||
               EqualsIgnoreCase(action, "OpenStratagem") ||
               EqualsIgnoreCase(action, "Stratagem") ||
               EqualsIgnoreCase(action, "StratagemOpen") ||
               EqualsIgnoreCase(action, "StratagemMenu") ||
               EqualsIgnoreCase(action, "StratagemList");
    }
    return false;
}

template <typename T>
void PushUnique(std::vector<T>& vec, T val) {
    if (std::find(vec.begin(), vec.end(), val) == vec.end()) {
        vec.push_back(val);
    }
}

void ApplyDirectionBindings(const std::vector<RawInputBinding>& bindings,
                            UINT& out_vk,
                            bool& out_from_file,
                            std::vector<UINT>& out_candidates) {
    std::vector<UINT> kb_vks;
    for (const auto& b : bindings) {
        if (!b.input_type.empty() && !EqualsIgnoreCase(b.input_type, "Button")) continue;
        if (!EqualsIgnoreCase(b.device_type, "Keyboard")) continue;
        const UINT vk = MapHd2KeyboardInputToVk(b.input, b.fixed_layout_id);
        if (IsValidKeyboardBindVk(vk)) {
            PushUnique(kb_vks, vk);
        }
    }
    if (!kb_vks.empty()) {
        out_vk = kb_vks.front();
        out_from_file = true;
        out_candidates = std::move(kb_vks);
    }
}

void ApplyOpenBindings(const std::vector<RawInputBinding>& bindings, Hd2InputSettings& out) {
    std::vector<Hd2OpenBinding> kb_mouse;
    GamepadButton gp_xbox = GamepadButton::None;
    OpenKeyBehavior gp_xbox_beh = OpenKeyBehavior::Hold;
    GamepadButton gp_ds = GamepadButton::None;
    OpenKeyBehavior gp_ds_beh = OpenKeyBehavior::Hold;

    for (const auto& b : bindings) {
        if (!b.input_type.empty() && !EqualsIgnoreCase(b.input_type, "Button")) continue;
        const OpenKeyBehavior beh = MapHd2TriggerToBehavior(b.trigger);
        if (EqualsIgnoreCase(b.device_type, "Keyboard")) {
            const UINT vk = MapHd2KeyboardInputToVk(b.input, b.fixed_layout_id);
            if (IsValidOpenKeyVk(vk)) {
                PushUnique(kb_mouse, Hd2OpenBinding{vk, beh});
            }
        } else if (EqualsIgnoreCase(b.device_type, "Mouse")) {
            const UINT vk = MapHd2MouseInputToVk(b.input);
            if (IsValidOpenKeyVk(vk)) {
                PushUnique(kb_mouse, Hd2OpenBinding{vk, beh});
            }
        } else if (EqualsIgnoreCase(b.device_type, "PadXBOX")) {
            const GamepadButton gb = MapHd2GamepadInputToButton(b.input);
            if (gb != GamepadButton::None && gp_xbox == GamepadButton::None) {
                gp_xbox = gb;
                gp_xbox_beh = beh;
            }
        } else if (EqualsIgnoreCase(b.device_type, "PadDS")) {
            const GamepadButton gb = MapHd2GamepadInputToButton(b.input);
            if (gb != GamepadButton::None && gp_ds == GamepadButton::None) {
                gp_ds = gb;
                gp_ds_beh = beh;
            }
        }
    }

    if (!kb_mouse.empty()) {
        // Prefer keyboard primary entry if both keyboard and mouse are multi-bound, while keeping all candidates.
        const auto keyboard = std::find_if(kb_mouse.begin(), kb_mouse.end(), [](const auto& b) {
            return IsValidKeyboardBindVk(b.vk);
        });
        const auto& primary = keyboard == kb_mouse.end() ? kb_mouse.front() : *keyboard;
        out.open_key_vk = primary.vk;
        out.open_key_behavior = primary.behavior;
        out.open_key_from_file = true;
        out.open_bindings = std::move(kb_mouse);
    }

    if (gp_xbox != GamepadButton::None) {
        out.gamepad_open_button = gp_xbox;
        out.gamepad_open_behavior = gp_xbox_beh;
        out.gamepad_open_from_file = true;
    } else if (gp_ds != GamepadButton::None) {
        out.gamepad_open_button = gp_ds;
        out.gamepad_open_behavior = gp_ds_beh;
        out.gamepad_open_from_file = true;
    }
}

bool VkEquivalent(UINT a, UINT b) noexcept {
    if (a == 0 || b == 0) return false;
    if (a == b) return true;
    auto is_ctrl = [](UINT v) { return v == VK_CONTROL || v == VK_LCONTROL || v == VK_RCONTROL; };
    auto is_shift = [](UINT v) { return v == VK_SHIFT || v == VK_LSHIFT || v == VK_RSHIFT; };
    auto is_alt = [](UINT v) { return v == VK_MENU || v == VK_LMENU || v == VK_RMENU; };
    if (a == VK_CONTROL && is_ctrl(b)) return true;
    if (b == VK_CONTROL && is_ctrl(a)) return true;
    if (a == VK_SHIFT && is_shift(b)) return true;
    if (b == VK_SHIFT && is_shift(a)) return true;
    if (a == VK_MENU && is_alt(b)) return true;
    if (b == VK_MENU && is_alt(a)) return true;
    return false;
}

bool MatchesAnyVk(UINT vk, UINT primary_vk, const std::vector<UINT>& candidates) noexcept {
    if (!candidates.empty()) {
        for (UINT cand : candidates) {
            if (VkEquivalent(vk, cand)) return true;
        }
        return false;
    }
    return VkEquivalent(vk, primary_vk);
}

// ============================================================================
// Steam loginusers.vdf parser
// ============================================================================

struct SteamRecentUser {
    uint64_t steam64 = 0;
    uint32_t account_id = 0;
};

SteamRecentUser ParseSteamMostRecentUserEx(std::string_view vdf_content) {
    vdf_content = StripUtf8Bom(vdf_content);
    constexpr uint64_t kSteamId64Base = 76561197960265728ULL;

    struct VdfTok {
        enum Kind { Eof, String, LBrace, RBrace } kind = Eof;
        std::string text;
    };

    size_t pos = 0;
    auto next_tok = [&]() -> VdfTok {
        while (pos < vdf_content.size()) {
            const char c = vdf_content[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos;
                continue;
            }
            if (c == '/' && pos + 1 < vdf_content.size() && vdf_content[pos + 1] == '/') {
                pos += 2;
                while (pos < vdf_content.size() && vdf_content[pos] != '\n') ++pos;
                continue;
            }
            if (c == '{') {
                ++pos;
                return VdfTok{VdfTok::LBrace, "{"};
            }
            if (c == '}') {
                ++pos;
                return VdfTok{VdfTok::RBrace, "}"};
            }
            if (c == '"') {
                ++pos;
                std::string s;
                while (pos < vdf_content.size()) {
                    const char ch = vdf_content[pos++];
                    if (ch == '"') break;
                    if (ch == '\\' && pos < vdf_content.size()) {
                        s.push_back(vdf_content[pos++]);
                    } else {
                        s.push_back(ch);
                    }
                }
                return VdfTok{VdfTok::String, std::move(s)};
            }
            const size_t start = pos;
            while (pos < vdf_content.size()) {
                const char ch = vdf_content[pos];
                if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' ||
                    ch == '{' || ch == '}' || ch == '"') {
                    break;
                }
                ++pos;
            }
            return VdfTok{VdfTok::String, std::string(vdf_content.substr(start, pos - start))};
        }
        return VdfTok{VdfTok::Eof, {}};
    };

    uint64_t best_recent_id = 0;
    uint64_t best_recent_ts = 0;
    uint64_t best_any_id = 0;
    uint64_t best_any_ts = 0;

    int depth = 0;
    bool in_users = false;
    uint64_t cur_steam64 = 0;
    bool cur_most_recent = false;
    uint64_t cur_ts = 0;
    std::string pending_key;

    auto finalize_user = [&]() {
        if (cur_steam64 > kSteamId64Base && (cur_steam64 - kSteamId64Base) <= 0xFFFFFFFFULL) {
            if (cur_most_recent) {
                if (best_recent_id == 0 || cur_ts >= best_recent_ts) {
                    best_recent_id = cur_steam64;
                    best_recent_ts = cur_ts;
                }
            }
            if (best_any_id == 0 || cur_ts >= best_any_ts) {
                best_any_id = cur_steam64;
                best_any_ts = cur_ts;
            }
        }
        cur_steam64 = 0;
        cur_most_recent = false;
        cur_ts = 0;
    };

    while (true) {
        const VdfTok t = next_tok();
        if (t.kind == VdfTok::Eof) break;
        if (t.kind == VdfTok::LBrace) {
            ++depth;
            if (depth == 1) {
                in_users = EqualsIgnoreCase(pending_key, "users");
            } else if (depth == 2 && in_users) {
                cur_steam64 = 0;
                cur_most_recent = false;
                cur_ts = 0;
                ParseUint64Sv(pending_key, cur_steam64);
            }
            pending_key.clear();
        } else if (t.kind == VdfTok::RBrace) {
            if (depth == 2 && in_users) {
                finalize_user();
            } else if (depth == 1) {
                in_users = false;
            }
            if (depth > 0) --depth;
            pending_key.clear();
        } else if (t.kind == VdfTok::String) {
            if (depth == 2 && in_users) {
                if (pending_key.empty()) {
                    pending_key = t.text;
                } else {
                    if (EqualsIgnoreCase(pending_key, "MostRecent")) {
                        cur_most_recent = (t.text == "1" || EqualsIgnoreCase(t.text, "true"));
                    } else if (EqualsIgnoreCase(pending_key, "Timestamp")) {
                        uint64_t ts = 0;
                        if (ParseUint64Sv(t.text, ts)) cur_ts = ts;
                    }
                    pending_key.clear();
                }
            } else {
                pending_key = t.text;
            }
        }
    }

    const uint64_t chosen = (best_recent_id != 0) ? best_recent_id : best_any_id;
    SteamRecentUser out{};
    if (chosen > kSteamId64Base && (chosen - kSteamId64Base) <= 0xFFFFFFFFULL) {
        out.steam64 = chosen;
        out.account_id = static_cast<uint32_t>(chosen - kSteamId64Base);
    }
    return out;
}

bool FilenameMatchesSteamUser(const std::wstring& filename_lower, const SteamRecentUser& user) {
    if (user.steam64 == 0 && user.account_id == 0) return false;
    wchar_t hex64[32]{};
    wchar_t dec64[32]{};
    wchar_t hex32[16]{};
    wchar_t dec32[16]{};
    std::swprintf(hex64, 32, L"%llx_", static_cast<unsigned long long>(user.steam64));
    std::swprintf(dec64, 32, L"%llu_", static_cast<unsigned long long>(user.steam64));
    std::swprintf(hex32, 16, L"%x_", static_cast<unsigned int>(user.account_id));
    std::swprintf(dec32, 16, L"%u_", static_cast<unsigned int>(user.account_id));
    return filename_lower.rfind(hex64, 0) == 0 ||
           filename_lower.rfind(dec64, 0) == 0 ||
           filename_lower.rfind(hex32, 0) == 0 ||
           filename_lower.rfind(dec32, 0) == 0;
}

bool IsAllAsciiDigits(const std::wstring& s) {
    if (s.empty()) return false;
    for (wchar_t ch : s) {
        if (ch < L'0' || ch > L'9') return false;
    }
    return true;
}

}  // namespace

CaptureBackend ResolveEffectiveCaptureBackend(CaptureBackend configured, const Hd2UserSettings& hd2_settings) noexcept {
    if (configured == CaptureBackend::Auto) {
        return (hd2_settings.found && hd2_settings.hdr_enabled)
                   ? CaptureBackend::WgcHdr
                   : CaptureBackend::GdiSafe;
    }
    return configured;
}

std::string FormatVkShortName(UINT vk, UiLanguage lang) {
    const bool en = IsEnglish(lang);
    switch (vk) {
        case 0:           return en ? "Unbound" : "未绑定";
        case VK_LBUTTON:  return en ? "LMB" : "鼠标左键";
        case VK_RBUTTON:  return en ? "RMB" : "鼠标右键";
        case VK_MBUTTON:  return en ? "MMB" : "鼠标中键";
        case VK_XBUTTON1: return en ? "Mouse X1" : "鼠标侧键X1";
        case VK_XBUTTON2: return en ? "Mouse X2" : "鼠标侧键X2";
        case VK_BACK:     return "Backspace";
        case VK_TAB:      return "Tab";
        case VK_RETURN:   return "Enter";
        case VK_SHIFT:    return "Shift";
        case VK_CONTROL:  return "Ctrl";
        case VK_MENU:     return "Alt";
        case VK_CAPITAL:  return "CapsLock";
        case VK_ESCAPE:   return "Esc";
        case VK_SPACE:    return "Space";
        case VK_PRIOR:    return "PgUp";
        case VK_NEXT:     return "PgDn";
        case VK_END:      return "End";
        case VK_HOME:     return "Home";
        case VK_LEFT:     return "←";
        case VK_UP:       return "↑";
        case VK_RIGHT:    return "→";
        case VK_DOWN:     return "↓";
        case VK_INSERT:   return "Ins";
        case VK_DELETE:   return "Del";
        case VK_LSHIFT:   return "LShift";
        case VK_RSHIFT:   return "RShift";
        case VK_LCONTROL: return "LCtrl";
        case VK_RCONTROL: return "RCtrl";
        case VK_LMENU:    return "LAlt";
        case VK_RMENU:    return "RAlt";
        case VK_MULTIPLY: return "Num*";
        case VK_ADD:      return "Num+";
        case VK_SUBTRACT: return "Num-";
        case VK_DECIMAL:  return "Num.";
        case VK_DIVIDE:   return "Num/";
        case VK_OEM_1:    return ";";
        case VK_OEM_PLUS: return "=";
        case VK_OEM_COMMA:  return ",";
        case VK_OEM_MINUS:  return "-";
        case VK_OEM_PERIOD: return ".";
        case VK_OEM_2:    return "/";
        case VK_OEM_3:    return "`";
        case VK_OEM_4:    return "[";
        case VK_OEM_5:    return "\\";
        case VK_OEM_6:    return "]";
        case VK_OEM_7:    return "'";
        default: break;
    }
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        return "Num" + std::to_string(vk - VK_NUMPAD0);
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        return "F" + std::to_string(vk - VK_F1 + 1);
    }
    return "VK_" + std::to_string(vk);
}

std::string Hd2UserSettings::Summary() const {
    if (!found) {
        return "HD2 user_settings.config not found";
    }
    const char* mode = borderless_fullscreen ? "borderless"
                       : (fullscreen ? "exclusive_fullscreen" : "windowed");
    char buf[160];
    if (screen_w > 0 && screen_h > 0) {
        std::snprintf(buf, sizeof(buf),
                      "%dx%d | %s | HDR=%s | ui_brightness=%.2f | hud_scale=%.2f",
                      screen_w, screen_h, mode,
                      hdr_enabled ? "on" : "off",
                      static_cast<double>(ui_brightness),
                      static_cast<double>(hud_scale));
    } else {
        std::snprintf(buf, sizeof(buf),
                      "unknown_res | %s | HDR=%s | ui_brightness=%.2f | hud_scale=%.2f",
                      mode,
                      hdr_enabled ? "on" : "off",
                      static_cast<double>(ui_brightness),
                      static_cast<double>(hud_scale));
    }
    return std::string(buf);
}

std::string Hd2UserSettings::KeybindSummary(UiLanguage lang) const {
    if (!HasKeybindInfo()) {
        return IsEnglish(lang) ? "Game keybinds not detected" : "未检测到游戏键位配置";
    }
    const bool en = IsEnglish(lang);
    const std::string open_str = FormatVkShortName(input.open_key_vk, lang);
    const char* beh_str = (input.open_key_behavior == OpenKeyBehavior::Toggle)
                              ? (en ? "Toggle" : "点按")
                              : (en ? "Hold" : "长按");
    std::string dir_str;
    switch (input.EffectiveDirectionPreset()) {
        case DirectionKeyPreset::Arrows:
            dir_str = en ? "Arrows (↑↓←→)" : "方向键 ↑↓←→";
            break;
        case DirectionKeyPreset::Wasd:
            dir_str = "WASD";
            break;
        case DirectionKeyPreset::Custom:
        default:
            dir_str = FormatVkShortName(input.dir_up_vk, lang) + "/" +
                      FormatVkShortName(input.dir_down_vk, lang) + "/" +
                      FormatVkShortName(input.dir_left_vk, lang) + "/" +
                      FormatVkShortName(input.dir_right_vk, lang);
            break;
    }
    return open_str + " (" + beh_str + ") + " + dir_str;
}

Hd2UserSettings ParseHd2UserSettingsContent(std::string_view content) {
    return ParseHd2UserSettingsContentEx(content, nullptr);
}

Hd2InputSettings ParseHd2InputSettingsContent(std::string_view content) {
    Hd2InputSettings out{};
    content = StripUtf8Bom(content);
    if (content.empty()) return out;
    out.file_found = true;

    SjsonLexer lex(content);
    std::vector<RawInputBinding> stratagem_open_bindings;
    std::vector<RawInputBinding> avatar_open_bindings;

    while (true) {
        const SjsonTok pk = lex.Peek();
        if (pk.kind == SjsonTokKind::Eof) break;
        if (pk.kind == SjsonTokKind::Comma) {
            lex.Next();
            continue;
        }
        if (pk.kind != SjsonTokKind::String && pk.kind != SjsonTokKind::Atom) {
            lex.Next();
            continue;
        }
        const SjsonTok sec_key = lex.Next();
        if (lex.Peek().kind == SjsonTokKind::Assign) lex.Next();

        const bool is_stratagem = EqualsIgnoreCase(sec_key.text, "Stratagem");
        const bool is_avatar = EqualsIgnoreCase(sec_key.text, "Avatar");
        if ((!is_stratagem && !is_avatar) || lex.Peek().kind != SjsonTokKind::LBrace) {
            SkipSjsonValue(lex, 0);
            continue;
        }

        lex.Next();  // consume '{'
        while (true) {
            const SjsonTok apk = lex.Peek();
            if (apk.kind == SjsonTokKind::Eof) break;
            if (apk.kind == SjsonTokKind::RBrace) {
                lex.Next();
                break;
            }
            if (apk.kind == SjsonTokKind::Comma) {
                lex.Next();
                continue;
            }
            if (apk.kind != SjsonTokKind::String && apk.kind != SjsonTokKind::Atom) {
                lex.Next();
                continue;
            }
            const SjsonTok act_key = lex.Next();
            if (lex.Peek().kind == SjsonTokKind::Assign) lex.Next();

            if (is_stratagem && EqualsIgnoreCase(act_key.text, "Up")) {
                const auto arr = ParseBindingArray(lex);
                ApplyDirectionBindings(arr, out.dir_up_vk, out.dir_up_from_file, out.dir_candidates_vk[0]);
            } else if (is_stratagem && EqualsIgnoreCase(act_key.text, "Down")) {
                const auto arr = ParseBindingArray(lex);
                ApplyDirectionBindings(arr, out.dir_down_vk, out.dir_down_from_file, out.dir_candidates_vk[1]);
            } else if (is_stratagem && EqualsIgnoreCase(act_key.text, "Left")) {
                const auto arr = ParseBindingArray(lex);
                ApplyDirectionBindings(arr, out.dir_left_vk, out.dir_left_from_file, out.dir_candidates_vk[2]);
            } else if (is_stratagem && EqualsIgnoreCase(act_key.text, "Right")) {
                const auto arr = ParseBindingArray(lex);
                ApplyDirectionBindings(arr, out.dir_right_vk, out.dir_right_from_file, out.dir_candidates_vk[3]);
            } else if (IsStratagemOpenActionName(sec_key.text, act_key.text)) {
                auto arr = ParseBindingArray(lex);
                if (is_stratagem && stratagem_open_bindings.empty()) {
                    stratagem_open_bindings = std::move(arr);
                } else if (is_avatar && avatar_open_bindings.empty()) {
                    avatar_open_bindings = std::move(arr);
                }
            } else {
                SkipSjsonValue(lex, 1);
            }
        }
    }

    if (!stratagem_open_bindings.empty()) {
        ApplyOpenBindings(stratagem_open_bindings, out);
    } else if (!avatar_open_bindings.empty()) {
        ApplyOpenBindings(avatar_open_bindings, out);
    }

    return out;
}

uint32_t ParseSteamMostRecentAccountId(std::string_view vdf_content) {
    return ParseSteamMostRecentUserEx(vdf_content).account_id;
}

Hd2ConfigMismatch ComputeHd2ConfigMismatch(const AppConfig& cfg, const Hd2UserSettings& hd2_settings) {
    Hd2ConfigMismatch m{};

    if (hd2_settings.HasKeybindInfo()) {
        const auto& in = hd2_settings.input;

        if (in.open_bindings.empty()) {
            m.open_key_mismatch = !VkEquivalent(cfg.open_key_vk, in.open_key_vk);
            m.open_behavior_mismatch = cfg.open_key_behavior != in.open_key_behavior;
        } else {
            bool key_matches = false;
            bool behavior_matches = false;
            bool pair_matches = false;
            for (const auto& binding : in.open_bindings) {
                const bool same_key = VkEquivalent(cfg.open_key_vk, binding.vk);
                const bool same_behavior = cfg.open_key_behavior == binding.behavior;
                key_matches |= same_key;
                behavior_matches |= same_behavior;
                pair_matches |= same_key && same_behavior;
            }
            m.open_key_mismatch = !key_matches;
            m.open_behavior_mismatch = key_matches ? !pair_matches : !behavior_matches;
        }

        std::array<UINT, 4> plugin_dirs{};
        if (cfg.direction_preset == DirectionKeyPreset::Arrows) {
            plugin_dirs = {VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};
        } else if (cfg.direction_preset == DirectionKeyPreset::Wasd) {
            plugin_dirs = {'W', 'S', 'A', 'D'};
        } else {
            plugin_dirs = {cfg.dir_up_vk, cfg.dir_down_vk, cfg.dir_left_vk, cfg.dir_right_vk};
        }
        const std::array<UINT, 4> game_dirs = {
            in.dir_up_vk,
            in.dir_down_vk,
            in.dir_left_vk,
            in.dir_right_vk,
        };
        for (size_t i = 0; i < 4; ++i) {
            if (!MatchesAnyVk(plugin_dirs[i], game_dirs[i], in.dir_candidates_vk[i])) {
                m.directions_mismatch = true;
                break;
            }
        }
    }

    if (hd2_settings.found && hd2_settings.hdr_enabled && cfg.capture_backend == CaptureBackend::GdiSafe) {
        m.hdr_mismatch = true;
    }

    return m;
}

bool ApplyHd2SettingsToConfig(AppConfig& cfg,
                              const Hd2UserSettings& hd2_settings,
                              bool sync_keybinds,
                              bool sync_hdr,
                              bool sync_gamepad) {
    bool changed = false;

    if (sync_keybinds && hd2_settings.HasKeybindInfo()) {
        const auto& in = hd2_settings.input;
        if (IsValidOpenKeyVk(in.open_key_vk) && cfg.open_key_vk != in.open_key_vk) {
            cfg.open_key_vk = in.open_key_vk;
            changed = true;
        }
        if (cfg.open_key_behavior != in.open_key_behavior) {
            cfg.open_key_behavior = in.open_key_behavior;
            changed = true;
        }
        const DirectionKeyPreset next_preset = in.EffectiveDirectionPreset();
        if (cfg.direction_preset != next_preset) {
            cfg.direction_preset = next_preset;
            changed = true;
        }
        if (cfg.dir_up_vk != in.dir_up_vk ||
            cfg.dir_down_vk != in.dir_down_vk ||
            cfg.dir_left_vk != in.dir_left_vk ||
            cfg.dir_right_vk != in.dir_right_vk) {
            cfg.dir_up_vk = in.dir_up_vk;
            cfg.dir_down_vk = in.dir_down_vk;
            cfg.dir_left_vk = in.dir_left_vk;
            cfg.dir_right_vk = in.dir_right_vk;
            changed = true;
        }
    }

    if (sync_gamepad && hd2_settings.input.gamepad_open_from_file) {
        if (hd2_settings.input.gamepad_open_button != GamepadButton::None &&
            cfg.gamepad.open_button != hd2_settings.input.gamepad_open_button) {
            cfg.gamepad.open_button = hd2_settings.input.gamepad_open_button;
            changed = true;
        }
        if (cfg.gamepad.open_behavior != hd2_settings.input.gamepad_open_behavior) {
            cfg.gamepad.open_behavior = hd2_settings.input.gamepad_open_behavior;
            changed = true;
        }
        if (cfg.gamepad.confirm_button != GamepadButton::None && cfg.gamepad.ConfirmWithOpenButton()) {
            cfg.gamepad.confirm_button = GamepadButton::None;
            changed = true;
        }
    }

    if (sync_hdr && hd2_settings.found) {
        if (cfg.capture_backend != CaptureBackend::Auto) {
            cfg.capture_backend = CaptureBackend::Auto;
            changed = true;
        }
    }

    return changed;
}

Hd2UserSettings ReadHd2UserSettingsFromDirs(const std::filesystem::path& hd2_dir,
                                            const std::vector<std::filesystem::path>& steam_roots) {
    try {
        Hd2UserSettings cfg{};
        bool saw_hud_scale = false;

        // 1. Read display & graphics settings from AppData\Arrowhead\Helldivers2\user_settings.config
        if (!hd2_dir.empty()) {
            std::string main_content;
            if (ReadConfigTextBounded(hd2_dir / L"user_settings.config", main_content)) {
                cfg = ParseHd2UserSettingsContentEx(main_content, &saw_hud_scale);
            }

            // Per-account gameplay/HUD settings (including hud_scale) in saves\*_user_settings.config
            if (!saw_hud_scale) {
                const std::filesystem::path saves_dir = hd2_dir / L"saves";
                std::error_code ec;
                if (std::filesystem::is_directory(saves_dir, ec) && !ec) {
                    struct SaveCandidate {
                        std::filesystem::file_time_type mtime{};
                        std::filesystem::path path;
                    };
                    std::vector<SaveCandidate> candidates;
                    for (std::filesystem::directory_iterator it(saves_dir, ec), end;
                         !ec && it != end;
                         it.increment(ec)) {
                        std::error_code f_ec;
                        if (!it->is_regular_file(f_ec) || f_ec) continue;
                        if (!IsSaveUserSettingsFilename(it->path().filename().wstring())) continue;
                        std::error_code t_ec;
                        const auto mt = it->last_write_time(t_ec);
                        candidates.push_back(SaveCandidate{
                            t_ec ? std::filesystem::file_time_type::min() : mt,
                            it->path(),
                        });
                    }
                    std::sort(candidates.begin(), candidates.end(), [](const SaveCandidate& a, const SaveCandidate& b) {
                        if (a.mtime != b.mtime) return a.mtime > b.mtime;
                        return a.path.wstring() > b.path.wstring();
                    });

                    for (const auto& cand : candidates) {
                        std::string save_content;
                        if (!ReadConfigTextBounded(cand.path, save_content)) continue;
                        bool save_saw_hud_scale = false;
                        const Hd2UserSettings save_cfg =
                            ParseHd2UserSettingsContentEx(save_content, &save_saw_hud_scale);
                        if (save_saw_hud_scale) {
                            cfg.hud_scale = save_cfg.hud_scale;
                            cfg.found = true;
                            break;
                        }
                    }
                }
            }
        }

        // 2. Discover MostRecent Steam account (for multi-account disambiguation)
        SteamRecentUser recent_user{};
        for (const auto& sroot : steam_roots) {
            if (sroot.empty()) continue;
            std::string vdf_text;
            if (ReadConfigTextBounded(sroot / L"config" / L"loginusers.vdf", vdf_text)) {
                recent_user = ParseSteamMostRecentUserEx(vdf_text);
                if (recent_user.account_id != 0) break;
            }
        }
        const std::wstring recent_account_dir =
            (recent_user.account_id != 0) ? std::to_wstring(recent_user.account_id) : std::wstring{};

        // 3. Collect input_settings.config candidates across AppData saves and Steam Cloud userdata
        struct InputCandidate {
            std::filesystem::file_time_type mtime{};
            bool matches_recent = false;
            bool is_steam_remote = false;
            std::filesystem::path path;
        };
        std::vector<InputCandidate> input_cands;

        auto push_input_cand = [&](const std::filesystem::path& p, bool matches_recent, bool is_steam_remote) {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(p, ec) || ec) return;
            const auto sz = std::filesystem::file_size(p, ec);
            if (ec || sz == 0) return;
            const auto mt = std::filesystem::last_write_time(p, ec);
            input_cands.push_back(InputCandidate{
                ec ? std::filesystem::file_time_type::min() : mt,
                matches_recent,
                is_steam_remote,
                p,
            });
        };

        if (!hd2_dir.empty()) {
            push_input_cand(hd2_dir / L"input_settings.config", false, false);
            const std::filesystem::path saves_dir = hd2_dir / L"saves";
            std::error_code ec;
            if (std::filesystem::is_directory(saves_dir, ec) && !ec) {
                for (std::filesystem::directory_iterator it(saves_dir, ec), end;
                     !ec && it != end;
                     it.increment(ec)) {
                    std::error_code f_ec;
                    if (!it->is_regular_file(f_ec) || f_ec) continue;
                    const std::wstring fname = it->path().filename().wstring();
                    if (!IsSaveInputSettingsFilename(fname)) continue;
                    const bool recent_match = FilenameMatchesSteamUser(ToLowerWide(fname), recent_user);
                    push_input_cand(it->path(), recent_match, false);
                }
            }
        }

        for (const auto& sroot : steam_roots) {
            if (sroot.empty()) continue;
            const std::filesystem::path userdata_dir = sroot / L"userdata";
            std::error_code ec;
            if (!std::filesystem::is_directory(userdata_dir, ec) || ec) continue;
            for (std::filesystem::directory_iterator it(userdata_dir, ec), end;
                 !ec && it != end;
                 it.increment(ec)) {
                std::error_code d_ec;
                if (!it->is_directory(d_ec) || d_ec) continue;
                const std::wstring acct_name = it->path().filename().wstring();
                if (!IsAllAsciiDigits(acct_name)) continue;
                const bool recent_match = (!recent_account_dir.empty() && acct_name == recent_account_dir);
                const std::filesystem::path app_dir = it->path() / L"553850";
                push_input_cand(app_dir / L"remote" / L"input_settings.config", recent_match, true);
                push_input_cand(app_dir / L"input_settings.config", recent_match, false);
            }
        }

        // Arbitrate candidates with a strict weak ordering:
        // Any candidate within 2s of the newest mtime forms the "fresh" tier (handling Steam Cloud +
        // local save writes occurring seconds apart); inside the fresh tier prefer MostRecent Steam
        // account, then Steam Cloud remote, then exact mtime.
        if (!input_cands.empty()) {
            auto max_mtime = input_cands.front().mtime;
            for (const auto& c : input_cands) {
                if (c.mtime > max_mtime) max_mtime = c.mtime;
            }
            constexpr auto kTieWindow = std::chrono::seconds(2);
            auto in_fresh_tier = [&](const InputCandidate& c) {
                return (max_mtime >= c.mtime) && ((max_mtime - c.mtime) <= kTieWindow);
            };
            std::sort(input_cands.begin(), input_cands.end(), [&](const InputCandidate& a, const InputCandidate& b) {
                const bool fa = in_fresh_tier(a);
                const bool fb = in_fresh_tier(b);
                if (fa != fb) return fa > fb;
                if (fa) {
                    if (a.matches_recent != b.matches_recent) return a.matches_recent > b.matches_recent;
                    if (a.is_steam_remote != b.is_steam_remote) return a.is_steam_remote > b.is_steam_remote;
                }
                if (a.mtime != b.mtime) return a.mtime > b.mtime;
                if (a.matches_recent != b.matches_recent) return a.matches_recent > b.matches_recent;
                if (a.is_steam_remote != b.is_steam_remote) return a.is_steam_remote > b.is_steam_remote;
                return a.path.wstring() > b.path.wstring();
            });
        }

        for (const auto& cand : input_cands) {
            std::string input_text;
            if (!ReadConfigTextBounded(cand.path, input_text)) continue;
            Hd2InputSettings parsed = ParseHd2InputSettingsContent(input_text);
            if (parsed.file_found) {
                parsed.source_path = cand.path.wstring();
                cfg.input = std::move(parsed);
                break;
            }
        }

        return cfg;
    } catch (...) {
        return Hd2UserSettings{};
    }
}

Hd2UserSettings ReadHd2UserSettingsFromDir(const std::filesystem::path& hd2_dir) {
    return ReadHd2UserSettingsFromDirs(hd2_dir, {});
}

Hd2UserSettings ReadHd2UserSettings() {
    return ReadHd2UserSettingsFromDirs(GetHd2AppDataDir(), GetSteamInstallRoots());
}

}  // namespace hd2
