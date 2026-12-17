#include "hd2_settings.hpp"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>

#include <algorithm>
#include <charconv>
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
    std::wstring lower;
    lower.reserve(filename.size());
    for (wchar_t ch : filename) {
        lower.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    constexpr std::wstring_view kExact = L"user_settings.config";
    constexpr std::wstring_view kSuffix = L"_user_settings.config";
    if (lower == kExact) return true;
    return lower.size() > kSuffix.size() &&
           lower.compare(lower.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0;
}

Hd2UserSettings ParseHd2UserSettingsContentEx(std::string_view content, bool* out_saw_hud_scale) {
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

}  // namespace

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

Hd2UserSettings ParseHd2UserSettingsContent(std::string_view content) {
    return ParseHd2UserSettingsContentEx(content, nullptr);
}

Hd2UserSettings ReadHd2UserSettingsFromDir(const std::filesystem::path& hd2_dir) {
    try {
        if (hd2_dir.empty()) return Hd2UserSettings{};

        Hd2UserSettings cfg{};
        bool saw_hud_scale = false;

        std::string main_content;
        if (ReadConfigTextBounded(hd2_dir / L"user_settings.config", main_content)) {
            cfg = ParseHd2UserSettingsContentEx(main_content, &saw_hud_scale);
        }

        // Helldivers 2 stores per-account gameplay/HUD settings (including hud_scale) in
        // saves\<steam_id_hex>_user_settings.config rather than the top-level user_settings.config.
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

        return cfg;
    } catch (...) {
        return Hd2UserSettings{};
    }
}

Hd2UserSettings ReadHd2UserSettings() {
    return ReadHd2UserSettingsFromDir(GetHd2AppDataDir());
}

}  // namespace hd2
