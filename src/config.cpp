#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>

namespace hd2 {

namespace {

std::string SanitizeHexColor(std::string_view raw, const std::string& fallback = "#38f2ff") {
    if (raw.size() == 7 && raw[0] == '#') {
        bool ok = true;
        for (size_t i = 1; i < 7; ++i) {
            if (!std::isxdigit(static_cast<unsigned char>(raw[i]))) {
                ok = false;
                break;
            }
        }
        if (ok) return std::string(raw);
    }
    return fallback;
}

nlohmann::json CrosshairToJson(const CrosshairConfig& ch) {
    return nlohmann::json{
        {"enabled", ch.enabled},
        {"toggle_hotkey_vk", ch.toggle_hotkey_vk},
        {"display_mode", static_cast<int>(ch.display_mode)},
        {"hide_on_mmb_ads", ch.hide_on_mmb_ads},
        {"style", static_cast<int>(ch.style)},
        {"color_hex", SanitizeHexColor(ch.color_hex)},
        {"opacity", ch.opacity},
        {"size_px", ch.size_px},
        {"thickness_px", ch.thickness_px},
        {"gap_px", ch.gap_px},
        {"dot_radius_px", ch.dot_radius_px},
        {"outline", ch.outline},
        {"offset_x", ch.offset_x},
        {"offset_y", ch.offset_y},
    };
}

void CrosshairFromJson(const nlohmann::json& j, CrosshairConfig& ch) {
    if (!j.is_object()) return;
    ch.enabled = j.value("enabled", ch.enabled);
    ch.toggle_hotkey_vk = j.value("toggle_hotkey_vk", ch.toggle_hotkey_vk);
    const int dm = j.value("display_mode", static_cast<int>(ch.display_mode));
    if (dm >= 0 && dm <= static_cast<int>(CrosshairDisplayMode::AlwaysInGame)) {
        ch.display_mode = static_cast<CrosshairDisplayMode>(dm);
    }
    ch.hide_on_mmb_ads = j.value("hide_on_mmb_ads", ch.hide_on_mmb_ads);
    const int st = j.value("style", static_cast<int>(ch.style));
    if (st >= 0 && st <= static_cast<int>(CrosshairStyle::TPost)) {
        ch.style = static_cast<CrosshairStyle>(st);
    }
    if (j.contains("color_hex") && j["color_hex"].is_string()) {
        ch.color_hex = SanitizeHexColor(j["color_hex"].get<std::string>(), ch.color_hex);
    }
    ch.opacity = std::clamp(j.value("opacity", ch.opacity), 0.25f, 1.00f);
    ch.size_px = std::clamp(j.value("size_px", ch.size_px), 4.0f, 36.0f);
    ch.thickness_px = std::clamp(j.value("thickness_px", ch.thickness_px), 1.0f, 5.0f);
    ch.gap_px = std::clamp(j.value("gap_px", ch.gap_px), 0.0f, 14.0f);
    ch.dot_radius_px = std::clamp(j.value("dot_radius_px", ch.dot_radius_px), 1.0f, 6.0f);
    ch.outline = j.value("outline", ch.outline);
    ch.offset_x = std::clamp(j.value("offset_x", ch.offset_x), -15, 15);
    ch.offset_y = std::clamp(j.value("offset_y", ch.offset_y), -15, 15);
}

nlohmann::json ProfileToJson(const ConfigProfile& p) {
    nlohmann::json loadout_arr = nlohmann::json::array();
    for (const auto& s : p.loadout_slots) loadout_arr.push_back(s);

    nlohmann::json custom_arr = nlohmann::json::array();
    for (const auto& cs : p.custom_slots) {
        custom_arr.push_back({
            {"stratagem_id", cs.stratagem_id},
            {"hotkey_vk", cs.hotkey_vk},
            {"hotkey_enabled", cs.hotkey_enabled},
        });
    }

    return nlohmann::json{
        {"id", p.id},
        {"name", p.name},
        {"wheel_source_mode", p.wheel_source_mode == WheelSourceMode::Loadout4Plus6 ? "loadout_4_plus_6" : "dynamic_hud"},
        {"pin_mission_sectors", p.pin_mission_sectors},
        {"loadout_slots", std::move(loadout_arr)},
        {"custom_slots", std::move(custom_arr)},
        {"crosshair", CrosshairToJson(p.crosshair)},
    };
}

ConfigProfile ProfileFromJson(const nlohmann::json& j, const ConfigProfile& fallback) {
    ConfigProfile p = fallback;
    if (!j.is_object()) return p;
    p.id = j.value("id", p.id);
    p.name = j.value("name", p.name);
    const std::string mode_str = j.value("wheel_source_mode", "dynamic_hud");
    p.wheel_source_mode = (mode_str == "loadout_4_plus_6")
                              ? WheelSourceMode::Loadout4Plus6
                              : WheelSourceMode::DynamicHud;
    p.pin_mission_sectors = j.value("pin_mission_sectors", p.pin_mission_sectors);
    if (j.contains("loadout_slots") && j["loadout_slots"].is_array()) {
        const auto& arr = j["loadout_slots"];
        for (size_t i = 0; i < 4 && i < arr.size(); ++i) {
            if (arr[i].is_string()) p.loadout_slots[i] = arr[i].get<std::string>();
        }
    }
    if (j.contains("custom_slots") && j["custom_slots"].is_array()) {
        const auto& arr = j["custom_slots"];
        for (size_t i = 0; i < 6 && i < arr.size(); ++i) {
            if (!arr[i].is_object()) continue;
            p.custom_slots[i].stratagem_id = arr[i].value("stratagem_id", p.custom_slots[i].stratagem_id);
            p.custom_slots[i].hotkey_vk = arr[i].value("hotkey_vk", p.custom_slots[i].hotkey_vk);
            p.custom_slots[i].hotkey_enabled = arr[i].value("hotkey_enabled", p.custom_slots[i].hotkey_enabled);
        }
    }
    if (j.contains("crosshair") && j["crosshair"].is_object()) {
        CrosshairFromJson(j["crosshair"], p.crosshair);
    }
    return p;
}

void CopyActiveToProfile(const AppConfig& cfg, ConfigProfile& dst) {
    dst.wheel_source_mode = cfg.wheel_source_mode;
    dst.pin_mission_sectors = cfg.pin_mission_sectors;
    dst.loadout_slots = cfg.loadout_slots;
    dst.custom_slots = cfg.custom_slots;
    dst.crosshair = cfg.crosshair;
}

void CopyProfileToActive(const ConfigProfile& src, AppConfig& cfg) {
    cfg.wheel_source_mode = src.wheel_source_mode;
    cfg.pin_mission_sectors = src.pin_mission_sectors;
    cfg.loadout_slots = src.loadout_slots;
    cfg.custom_slots = src.custom_slots;
    cfg.crosshair = src.crosshair;
}

std::string MakeUniqueProfileId(const AppConfig& cfg, std::string_view name) {
    std::string slug;
    for (unsigned char c : name) {
        if (std::isalnum(c)) {
            slug.push_back(static_cast<char>(std::tolower(c)));
        } else if (!slug.empty() && slug.back() != '_') {
            slug.push_back('_');
        }
    }
    while (!slug.empty() && slug.back() == '_') slug.pop_back();
    if (slug.empty()) slug = "profile";

    auto exists = [&](const std::string& cand) {
        return std::any_of(cfg.profiles.begin(), cfg.profiles.end(),
                           [&](const ConfigProfile& p) { return p.id == cand; });
    };
    if (!exists(slug)) return slug;
    for (int n = 2; n < 1000; ++n) {
        std::string cand = slug + "_" + std::to_string(n);
        if (!exists(cand)) return cand;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "profile_%llu", static_cast<unsigned long long>(GetTickCount64()));
    return std::string(buf);
}

}  // namespace

void EnsureProfilesInitialized(AppConfig& cfg) {
    if (cfg.profiles.empty()) {
        ConfigProfile def{};
        def.id = "default";
        def.name = IsEnglish(cfg.language) ? "Default" : "默认配置";
        CopyActiveToProfile(cfg, def);
        cfg.profiles.push_back(std::move(def));
        cfg.active_profile_id = "default";
        return;
    }
    auto it = std::find_if(cfg.profiles.begin(), cfg.profiles.end(),
                           [&](const ConfigProfile& p) { return p.id == cfg.active_profile_id; });
    if (it == cfg.profiles.end()) {
        cfg.active_profile_id = cfg.profiles.front().id;
    }
}

void SyncActiveFieldsToProfile(AppConfig& cfg) {
    EnsureProfilesInitialized(cfg);
    for (auto& p : cfg.profiles) {
        if (p.id == cfg.active_profile_id) {
            CopyActiveToProfile(cfg, p);
            return;
        }
    }
}

bool SwitchActiveProfile(AppConfig& cfg, const std::string& profile_id) {
    EnsureProfilesInitialized(cfg);
    if (profile_id == cfg.active_profile_id) return true;
    auto target = std::find_if(cfg.profiles.begin(), cfg.profiles.end(),
                               [&](const ConfigProfile& p) { return p.id == profile_id; });
    if (target == cfg.profiles.end()) return false;

    SyncActiveFieldsToProfile(cfg);
    cfg.active_profile_id = target->id;
    CopyProfileToActive(*target, cfg);
    return true;
}

std::string CreateProfileFromActive(AppConfig& cfg, const std::string& name) {
    SyncActiveFieldsToProfile(cfg);
    std::string trimmed = name;
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) trimmed.pop_back();
    if (trimmed.empty()) {
        trimmed = IsEnglish(cfg.language)
                      ? ("Profile " + std::to_string(cfg.profiles.size() + 1))
                      : ("预设 " + std::to_string(cfg.profiles.size() + 1));
    }
    if (trimmed.size() > 48) trimmed.resize(48);

    ConfigProfile p{};
    p.id = MakeUniqueProfileId(cfg, trimmed);
    p.name = trimmed;
    CopyActiveToProfile(cfg, p);
    const std::string new_id = p.id;
    cfg.profiles.push_back(std::move(p));
    cfg.active_profile_id = new_id;
    return new_id;
}

bool RenameProfile(AppConfig& cfg, const std::string& profile_id, const std::string& new_name) {
    EnsureProfilesInitialized(cfg);
    std::string trimmed = new_name;
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) trimmed.pop_back();
    if (trimmed.empty()) return false;
    if (trimmed.size() > 48) trimmed.resize(48);

    for (auto& p : cfg.profiles) {
        if (p.id == profile_id) {
            p.name = trimmed;
            return true;
        }
    }
    return false;
}

bool DeleteProfile(AppConfig& cfg, const std::string& profile_id) {
    EnsureProfilesInitialized(cfg);
    if (cfg.profiles.size() <= 1) return false;
    auto it = std::find_if(cfg.profiles.begin(), cfg.profiles.end(),
                           [&](const ConfigProfile& p) { return p.id == profile_id; });
    if (it == cfg.profiles.end()) return false;
    const bool deleting_active = (it->id == cfg.active_profile_id);
    cfg.profiles.erase(it);
    if (deleting_active) {
        cfg.active_profile_id = cfg.profiles.front().id;
        CopyProfileToActive(cfg.profiles.front(), cfg);
    }
    return true;
}

AppConfig DefaultConfig() {
    AppConfig cfg{};
    cfg.language = UiLanguage::ZhCn;
    cfg.wheel_source_mode = WheelSourceMode::DynamicHud;
    cfg.open_key_vk = VK_LCONTROL;
    cfg.open_key_behavior = OpenKeyBehavior::Hold;
    cfg.trigger_mode = TriggerMode::ReleaseOpenKey;
    cfg.trigger_custom_vk = VK_SPACE;
    cfg.direction_preset = DirectionKeyPreset::Arrows;
    cfg.dir_up_vk = VK_UP;
    cfg.dir_down_vk = VK_DOWN;
    cfg.dir_left_vk = VK_LEFT;
    cfg.dir_right_vk = VK_RIGHT;

    // Sensible defaults for the 6 custom slots (fully editable by user in Settings UI).
    cfg.custom_slots[0].stratagem_id = "reinforce";
    cfg.custom_slots[1].stratagem_id = "resupply";
    cfg.custom_slots[2].stratagem_id = "hellbomb";
    cfg.custom_slots[3].stratagem_id = "eagle_rearm";
    cfg.custom_slots[4].stratagem_id = "seaf_artillery";
    cfg.custom_slots[5].stratagem_id = "sos_beacon";

    EnsureProfilesInitialized(cfg);
    return cfg;
}

nlohmann::json ConfigToJson(const AppConfig& cfg) {
    AppConfig synced = cfg;
    SyncActiveFieldsToProfile(synced);

    nlohmann::json loadout_arr = nlohmann::json::array();
    for (const auto& s : synced.loadout_slots) loadout_arr.push_back(s);

    nlohmann::json custom_arr = nlohmann::json::array();
    for (const auto& cs : synced.custom_slots) {
        custom_arr.push_back({
            {"stratagem_id", cs.stratagem_id},
            {"hotkey_vk", cs.hotkey_vk},
            {"hotkey_enabled", cs.hotkey_enabled},
        });
    }

    nlohmann::json profiles_arr = nlohmann::json::array();
    for (const auto& p : synced.profiles) {
        profiles_arr.push_back(ProfileToJson(p));
    }

    return nlohmann::json{
        {"schema_version", 2},
        {"language", LanguageToString(synced.language)},
        {"wheel_source_mode", synced.wheel_source_mode == WheelSourceMode::Loadout4Plus6 ? "loadout_4_plus_6" : "dynamic_hud"},
        {"open_key_vk", synced.open_key_vk},
        {"open_key_behavior", synced.open_key_behavior == OpenKeyBehavior::Toggle ? "toggle" : "hold"},
        {"trigger_mode", static_cast<int>(synced.trigger_mode)},
        {"trigger_custom_vk", synced.trigger_custom_vk},
        {"direction_preset", static_cast<int>(synced.direction_preset)},
        {"dir_up_vk", synced.dir_up_vk},
        {"dir_down_vk", synced.dir_down_vk},
        {"dir_left_vk", synced.dir_left_vk},
        {"dir_right_vk", synced.dir_right_vk},
        {"key_hold_ms", synced.key_hold_ms},
        {"key_gap_ms", synced.key_gap_ms},
        {"post_open_delay_ms", synced.post_open_delay_ms},
        {"hud_settle_delay_ms", synced.hud_settle_delay_ms},
        {"only_in_game", synced.only_in_game},
        {"hud_always_visible_poll", synced.hud_always_visible_poll},
        {"pin_mission_sectors", synced.pin_mission_sectors},
        {"auto_sync_wiki_on_start", synced.auto_sync_wiki_on_start},
        {"debug_save_hud_captures", synced.debug_save_hud_captures},
        {"enable_file_logging", synced.enable_file_logging},
        {"capture_backend", CaptureBackendToString(synced.capture_backend)},
        {"wheel_deadzone_px", synced.wheel_deadzone_px},
        {"wheel_max_radius_px", synced.wheel_max_radius_px},
        {"wheel_mouse_sensitivity", synced.wheel_mouse_sensitivity},
        {"wheel_scale", synced.wheel_scale},
        {"wheel_opacity", synced.wheel_opacity},
        {"repeat_last_hotkey_vk", synced.repeat_last_hotkey_vk},
        {"crosshair", CrosshairToJson(synced.crosshair)},
        {"loadout_slots", std::move(loadout_arr)},
        {"custom_slots", std::move(custom_arr)},
        {"loadout_scan_hotkey_vk", synced.loadout_scan_hotkey_vk},
        {"loadout_anchor_rect", {
            {"x", synced.loadout_anchor_rect.x},
            {"y", synced.loadout_anchor_rect.y},
            {"w", synced.loadout_anchor_rect.w},
            {"h", synced.loadout_anchor_rect.h},
        }},
        {"active_profile_id", synced.active_profile_id},
        {"profiles", std::move(profiles_arr)},
    };
}

void ConfigFromJson(const nlohmann::json& j, AppConfig& cfg) {
    if (!j.is_object()) return;

    if (j.contains("language") && j["language"].is_string()) {
        cfg.language = StringToLanguage(j["language"].get<std::string>());
    }

    const std::string mode_str = j.value("wheel_source_mode", "dynamic_hud");
    cfg.wheel_source_mode = (mode_str == "loadout_4_plus_6")
                                ? WheelSourceMode::Loadout4Plus6
                                : WheelSourceMode::DynamicHud;

    cfg.open_key_vk = j.value("open_key_vk", cfg.open_key_vk);
    if (cfg.open_key_vk == 0) cfg.open_key_vk = VK_LCONTROL;

    const std::string beh = j.value("open_key_behavior", "hold");
    cfg.open_key_behavior = (beh == "toggle") ? OpenKeyBehavior::Toggle : OpenKeyBehavior::Hold;

    const int tm = j.value("trigger_mode", static_cast<int>(cfg.trigger_mode));
    if (tm >= 0 && tm <= static_cast<int>(TriggerMode::CustomKey)) {
        cfg.trigger_mode = static_cast<TriggerMode>(tm);
    }
    cfg.trigger_custom_vk = j.value("trigger_custom_vk", cfg.trigger_custom_vk);

    const int dp = j.value("direction_preset", static_cast<int>(cfg.direction_preset));
    if (dp >= 0 && dp <= static_cast<int>(DirectionKeyPreset::Custom)) {
        cfg.direction_preset = static_cast<DirectionKeyPreset>(dp);
    }

    if (cfg.direction_preset == DirectionKeyPreset::Arrows) {
        cfg.dir_up_vk = VK_UP;
        cfg.dir_down_vk = VK_DOWN;
        cfg.dir_left_vk = VK_LEFT;
        cfg.dir_right_vk = VK_RIGHT;
    } else if (cfg.direction_preset == DirectionKeyPreset::Wasd) {
        cfg.dir_up_vk = 'W';
        cfg.dir_down_vk = 'S';
        cfg.dir_left_vk = 'A';
        cfg.dir_right_vk = 'D';
    } else {
        cfg.dir_up_vk = j.value("dir_up_vk", cfg.dir_up_vk);
        cfg.dir_down_vk = j.value("dir_down_vk", cfg.dir_down_vk);
        cfg.dir_left_vk = j.value("dir_left_vk", cfg.dir_left_vk);
        cfg.dir_right_vk = j.value("dir_right_vk", cfg.dir_right_vk);
    }

    cfg.key_hold_ms = std::clamp(j.value("key_hold_ms", cfg.key_hold_ms), 12, 150);
    cfg.key_gap_ms = std::clamp(j.value("key_gap_ms", cfg.key_gap_ms), 12, 150);
    cfg.post_open_delay_ms = std::clamp(j.value("post_open_delay_ms", cfg.post_open_delay_ms), 15, 200);
    cfg.hud_settle_delay_ms = std::clamp(j.value("hud_settle_delay_ms", cfg.hud_settle_delay_ms), 50, 500);

    cfg.only_in_game = j.value("only_in_game", cfg.only_in_game);
    cfg.hud_always_visible_poll = j.value("hud_always_visible_poll", cfg.hud_always_visible_poll);
    cfg.pin_mission_sectors = j.value("pin_mission_sectors", cfg.pin_mission_sectors);
    cfg.auto_sync_wiki_on_start = j.value("auto_sync_wiki_on_start", cfg.auto_sync_wiki_on_start);
    cfg.debug_save_hud_captures = j.value("debug_save_hud_captures", cfg.debug_save_hud_captures);
    cfg.enable_file_logging = j.value("enable_file_logging", cfg.enable_file_logging);
    if (j.contains("capture_backend") && j["capture_backend"].is_string()) {
        cfg.capture_backend = StringToCaptureBackend(j["capture_backend"].get<std::string>());
    }

    cfg.wheel_deadzone_px = std::clamp(j.value("wheel_deadzone_px", cfg.wheel_deadzone_px), 10.0f, 120.0f);
    cfg.wheel_max_radius_px = std::clamp(j.value("wheel_max_radius_px", cfg.wheel_max_radius_px),
                                         cfg.wheel_deadzone_px + 20.0f, 280.0f);
    cfg.wheel_mouse_sensitivity = std::clamp(j.value("wheel_mouse_sensitivity", cfg.wheel_mouse_sensitivity), 0.20f, 2.00f);
    cfg.wheel_scale = std::clamp(j.value("wheel_scale", cfg.wheel_scale), 0.65f, 1.60f);
    cfg.wheel_opacity = std::clamp(j.value("wheel_opacity", cfg.wheel_opacity), 0.35f, 1.00f);

    cfg.repeat_last_hotkey_vk = j.value("repeat_last_hotkey_vk", cfg.repeat_last_hotkey_vk);
    if (j.contains("crosshair") && j["crosshair"].is_object()) {
        CrosshairFromJson(j["crosshair"], cfg.crosshair);
    }

    if (j.contains("loadout_slots") && j["loadout_slots"].is_array()) {
        const auto& arr = j["loadout_slots"];
        for (size_t i = 0; i < 4 && i < arr.size(); ++i) {
            if (arr[i].is_string()) cfg.loadout_slots[i] = arr[i].get<std::string>();
        }
    }

    if (j.contains("custom_slots") && j["custom_slots"].is_array()) {
        const auto& arr = j["custom_slots"];
        for (size_t i = 0; i < 6 && i < arr.size(); ++i) {
            if (!arr[i].is_object()) continue;
            cfg.custom_slots[i].stratagem_id = arr[i].value("stratagem_id", cfg.custom_slots[i].stratagem_id);
            cfg.custom_slots[i].hotkey_vk = arr[i].value("hotkey_vk", cfg.custom_slots[i].hotkey_vk);
            cfg.custom_slots[i].hotkey_enabled = arr[i].value("hotkey_enabled", cfg.custom_slots[i].hotkey_enabled);
        }
    }

    cfg.loadout_scan_hotkey_vk = j.value("loadout_scan_hotkey_vk", cfg.loadout_scan_hotkey_vk);
    if (j.contains("loadout_anchor_rect") && j["loadout_anchor_rect"].is_object()) {
        const auto& r = j["loadout_anchor_rect"];
        cfg.loadout_anchor_rect.x = r.value("x", 0);
        cfg.loadout_anchor_rect.y = r.value("y", 0);
        cfg.loadout_anchor_rect.w = r.value("w", 0);
        cfg.loadout_anchor_rect.h = r.value("h", 0);
    }

    if (j.contains("profiles") && j["profiles"].is_array() && !j["profiles"].empty()) {
        std::vector<ConfigProfile> parsed;
        ConfigProfile base{};
        CopyActiveToProfile(cfg, base);
        for (const auto& pj : j["profiles"]) {
            if (!pj.is_object()) continue;
            ConfigProfile p = ProfileFromJson(pj, base);
            if (!p.id.empty() && !p.name.empty()) {
                bool dup = std::any_of(parsed.begin(), parsed.end(),
                                       [&](const ConfigProfile& e) { return e.id == p.id; });
                if (!dup) parsed.push_back(std::move(p));
            }
        }
        if (!parsed.empty()) {
            cfg.profiles = std::move(parsed);
        }
    }
    if (j.contains("active_profile_id") && j["active_profile_id"].is_string()) {
        cfg.active_profile_id = j["active_profile_id"].get<std::string>();
    }
    SyncActiveFieldsToProfile(cfg);
}

bool LoadConfigFile(const std::filesystem::path& path, AppConfig& cfg, std::string& err_out) {
    cfg = DefaultConfig();
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        err_out = "Config file not found, using defaults";
        return false;
    }
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        ConfigFromJson(j, cfg);
        return true;
    } catch (const std::exception& ex) {
        err_out = std::string("Config JSON error: ") + ex.what();
        return false;
    }
}

bool SaveConfigFile(const std::filesystem::path& path, const AppConfig& cfg, std::string& err_out) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto tmp = path.wstring() + L".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            err_out = "Cannot open temp config file for writing";
            return false;
        }
        ofs << ConfigToJson(cfg).dump(2);
        if (!ofs.good()) {
            err_out = "Failed writing config file";
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        err_out = "Failed replacing config.json";
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

}  // namespace hd2
