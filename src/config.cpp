#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <stdexcept>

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

bool JsonBool(const nlohmann::json& j, const char* key, bool fallback) {
    auto it = j.find(key);
    return (it != j.end() && it->is_boolean()) ? it->get<bool>() : fallback;
}

int JsonInt(const nlohmann::json& j, const char* key, int fallback) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return fallback;
    const double v = it->get<double>();
    if (!std::isfinite(v)) return fallback;
    return static_cast<int>(std::lround(std::clamp(v, -2147483647.0, 2147483647.0)));
}

UINT JsonUint(const nlohmann::json& j, const char* key, UINT fallback) {
    auto it = j.find(key);
    if (it == j.end()) return fallback;
    if (it->is_number_unsigned()) {
        const uint64_t v = it->get<uint64_t>();
        return (v <= 0xFFFFFFFFull) ? static_cast<UINT>(v) : fallback;
    }
    if (it->is_number_integer()) {
        const int64_t v = it->get<int64_t>();
        return (v >= 0 && v <= 0xFFFFFFFFLL) ? static_cast<UINT>(v) : fallback;
    }
    return fallback;
}

float JsonFloat(const nlohmann::json& j, const char* key, float fallback) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return fallback;
    const double v = it->get<double>();
    return std::isfinite(v) ? static_cast<float>(v) : fallback;
}

std::string JsonString(const nlohmann::json& j, const char* key, const std::string& fallback) {
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : fallback;
}

void CrosshairFromJson(const nlohmann::json& j, CrosshairConfig& ch) {
    if (!j.is_object()) return;
    ch.enabled = JsonBool(j, "enabled", ch.enabled);
    ch.toggle_hotkey_vk = JsonUint(j, "toggle_hotkey_vk", ch.toggle_hotkey_vk);
    const int dm = JsonInt(j, "display_mode", static_cast<int>(ch.display_mode));
    if (dm >= 0 && dm <= static_cast<int>(CrosshairDisplayMode::AlwaysInGame)) {
        ch.display_mode = static_cast<CrosshairDisplayMode>(dm);
    }
    ch.hide_on_mmb_ads = JsonBool(j, "hide_on_mmb_ads", ch.hide_on_mmb_ads);
    const int st = JsonInt(j, "style", static_cast<int>(ch.style));
    if (st >= 0 && st <= static_cast<int>(CrosshairStyle::TPost)) {
        ch.style = static_cast<CrosshairStyle>(st);
    }
    if (j.contains("color_hex") && j["color_hex"].is_string()) {
        ch.color_hex = SanitizeHexColor(j["color_hex"].get<std::string>(), ch.color_hex);
    }
    ch.opacity = std::clamp(JsonFloat(j, "opacity", ch.opacity), 0.25f, 1.00f);
    ch.size_px = std::clamp(JsonFloat(j, "size_px", ch.size_px), 4.0f, 36.0f);
    ch.thickness_px = std::clamp(JsonFloat(j, "thickness_px", ch.thickness_px), 1.0f, 5.0f);
    ch.gap_px = std::clamp(JsonFloat(j, "gap_px", ch.gap_px), 0.0f, 14.0f);
    ch.dot_radius_px = std::clamp(JsonFloat(j, "dot_radius_px", ch.dot_radius_px), 1.0f, 6.0f);
    ch.outline = JsonBool(j, "outline", ch.outline);
    ch.offset_x = std::clamp(JsonInt(j, "offset_x", ch.offset_x), -15, 15);
    ch.offset_y = std::clamp(JsonInt(j, "offset_y", ch.offset_y), -15, 15);
}

nlohmann::json GamepadToJson(const GamepadConfig& gp) {
    return nlohmann::json{
        {"enabled", gp.enabled},
        {"open_button", static_cast<int>(gp.open_button)},
        {"open_behavior", gp.open_behavior == OpenKeyBehavior::Toggle ? "toggle" : "hold"},
        {"select_stick", static_cast<int>(gp.select_stick)},
        {"confirm_button", static_cast<int>(gp.confirm_button)},
        {"repeat_last_button", static_cast<int>(gp.repeat_last_button)},
        {"stick_deadzone", gp.stick_deadzone},
        {"aim_crosshair_on_lt", gp.aim_crosshair_on_lt},
    };
}

void GamepadFromJson(const nlohmann::json& j, GamepadConfig& gp) {
    if (!j.is_object()) return;
    if (j.contains("enabled") && j["enabled"].is_boolean()) {
        gp.enabled = j["enabled"].get<bool>();
    }
    if (j.contains("open_button") && j["open_button"].is_number_integer()) {
        const int v = std::clamp(j["open_button"].get<int>(),
                                 static_cast<int>(GamepadButton::None),
                                 static_cast<int>(GamepadButton::DpadRight));
        gp.open_button = static_cast<GamepadButton>(v);
    }
    if (j.contains("open_behavior") && j["open_behavior"].is_string()) {
        const std::string beh = j["open_behavior"].get<std::string>();
        gp.open_behavior = (beh == "toggle") ? OpenKeyBehavior::Toggle : OpenKeyBehavior::Hold;
    }
    if (j.contains("select_stick") && j["select_stick"].is_number_integer()) {
        const int v = std::clamp(j["select_stick"].get<int>(),
                                 static_cast<int>(GamepadStick::RightStick),
                                 static_cast<int>(GamepadStick::LeftStick));
        gp.select_stick = static_cast<GamepadStick>(v);
    }
    if (j.contains("confirm_button") && j["confirm_button"].is_number_integer()) {
        const int v = std::clamp(j["confirm_button"].get<int>(),
                                 static_cast<int>(GamepadButton::None),
                                 static_cast<int>(GamepadButton::DpadRight));
        gp.confirm_button = static_cast<GamepadButton>(v);
    }
    if (j.contains("repeat_last_button") && j["repeat_last_button"].is_number_integer()) {
        const int v = std::clamp(j["repeat_last_button"].get<int>(),
                                 static_cast<int>(GamepadButton::None),
                                 static_cast<int>(GamepadButton::DpadRight));
        gp.repeat_last_button = static_cast<GamepadButton>(v);
    }
    if (j.contains("stick_deadzone") && j["stick_deadzone"].is_number()) {
        gp.stick_deadzone = std::clamp(j["stick_deadzone"].get<float>(), 0.15f, 0.65f);
    }
    if (j.contains("aim_crosshair_on_lt") && j["aim_crosshair_on_lt"].is_boolean()) {
        gp.aim_crosshair_on_lt = j["aim_crosshair_on_lt"].get<bool>();
    }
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
    p.id = JsonString(j, "id", p.id);
    p.name = JsonString(j, "name", p.name);
    if (j.contains("wheel_source_mode") && j["wheel_source_mode"].is_string()) {
        const std::string mode_str = j["wheel_source_mode"].get<std::string>();
        p.wheel_source_mode = (mode_str == "loadout_4_plus_6")
                                  ? WheelSourceMode::Loadout4Plus6
                                  : WheelSourceMode::DynamicHud;
    }
    p.pin_mission_sectors = JsonBool(j, "pin_mission_sectors", p.pin_mission_sectors);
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
            p.custom_slots[i].stratagem_id = JsonString(arr[i], "stratagem_id", p.custom_slots[i].stratagem_id);
            p.custom_slots[i].hotkey_vk = JsonUint(arr[i], "hotkey_vk", p.custom_slots[i].hotkey_vk);
            p.custom_slots[i].hotkey_enabled = JsonBool(arr[i], "hotkey_enabled", p.custom_slots[i].hotkey_enabled);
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

nlohmann::json LoadoutPresetToJson(const LoadoutPreset& lp) {
    nlohmann::json slots = nlohmann::json::array();
    for (const auto& s : lp.slots) slots.push_back(s);
    return nlohmann::json{
        {"id", lp.id},
        {"name", lp.name},
        {"slots", std::move(slots)},
    };
}

LoadoutPreset LoadoutPresetFromJson(const nlohmann::json& j) {
    LoadoutPreset lp{};
    if (!j.is_object()) return lp;
    lp.id = JsonString(j, "id", std::string());
    lp.name = TruncateUtf8Safe(JsonString(j, "name", std::string()), 48);
    if (j.contains("slots") && j["slots"].is_array()) {
        const auto& arr = j["slots"];
        for (size_t i = 0; i < 4 && i < arr.size(); ++i) {
            if (arr[i].is_string()) lp.slots[i] = arr[i].get<std::string>();
        }
    }
    return lp;
}

std::string MakeUniqueLoadoutPresetId(const AppConfig& cfg, std::string_view name) {
    std::string base = "lp_";
    for (unsigned char c : name) {
        if (std::isalnum(c)) {
            base.push_back(static_cast<char>(std::tolower(c)));
        } else if ((c == ' ' || c == '-' || c == '_') && base.back() != '_') {
            base.push_back('_');
        }
        if (base.size() >= 24) break;
    }
    while (base.size() > 3 && base.back() == '_') base.pop_back();
    if (base.size() <= 3) base = "lp_preset";

    auto exists = [&](const std::string& cand) {
        return std::any_of(cfg.loadout_presets.begin(), cfg.loadout_presets.end(),
                           [&](const LoadoutPreset& p) { return p.id == cand; });
    };
    if (!exists(base)) return base;
    for (int n = 2; n < 1000; ++n) {
        std::string cand = base + "_" + std::to_string(n);
        if (!exists(cand)) return cand;
    }
    return base + "_x";
}

}  // namespace

void EnsureLoadoutPresetsInitialized(AppConfig& cfg) {
    if (cfg.loadout_presets.empty()) {
        LoadoutPreset def{};
        def.id = "default_loadout";
        def.name = IsEnglish(cfg.language) ? "Default Loadout" : "默认配装";
        def.slots = cfg.loadout_slots;
        cfg.loadout_presets.push_back(std::move(def));
        cfg.active_loadout_preset_id = "default_loadout";
        return;
    }
    const bool found = std::any_of(cfg.loadout_presets.begin(), cfg.loadout_presets.end(),
                                   [&](const LoadoutPreset& p) { return p.id == cfg.active_loadout_preset_id; });
    if (!found) {
        cfg.active_loadout_preset_id = cfg.loadout_presets.front().id;
    }
}

const LoadoutPreset* GetActiveLoadoutPreset(const AppConfig& cfg) {
    for (const auto& p : cfg.loadout_presets) {
        if (p.id == cfg.active_loadout_preset_id) return &p;
    }
    return cfg.loadout_presets.empty() ? nullptr : &cfg.loadout_presets.front();
}

std::string CreateLoadoutPreset(AppConfig& cfg, const std::string& name, const std::array<std::string, 4>& slots) {
    EnsureLoadoutPresetsInitialized(cfg);
    std::string trimmed = name;
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) trimmed.pop_back();
    if (trimmed.empty()) {
        trimmed = IsEnglish(cfg.language)
                      ? ("Loadout " + std::to_string(cfg.loadout_presets.size() + 1))
                      : ("配装方案 " + std::to_string(cfg.loadout_presets.size() + 1));
    }
    trimmed = TruncateUtf8Safe(trimmed, 48);

    LoadoutPreset lp{};
    lp.id = MakeUniqueLoadoutPresetId(cfg, trimmed);
    lp.name = trimmed;
    lp.slots = slots;
    const std::string new_id = lp.id;
    cfg.loadout_presets.push_back(std::move(lp));
    cfg.active_loadout_preset_id = new_id;
    return new_id;
}

bool SwitchActiveLoadoutPreset(AppConfig& cfg, const std::string& preset_id) {
    EnsureLoadoutPresetsInitialized(cfg);
    auto it = std::find_if(cfg.loadout_presets.begin(), cfg.loadout_presets.end(),
                           [&](const LoadoutPreset& p) { return p.id == preset_id; });
    if (it == cfg.loadout_presets.end()) return false;
    cfg.active_loadout_preset_id = it->id;
    return true;
}

bool RenameLoadoutPreset(AppConfig& cfg, const std::string& preset_id, const std::string& new_name) {
    EnsureLoadoutPresetsInitialized(cfg);
    std::string trimmed = new_name;
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) trimmed.pop_back();
    if (trimmed.empty()) return false;
    trimmed = TruncateUtf8Safe(trimmed, 48);

    for (auto& p : cfg.loadout_presets) {
        if (p.id == preset_id) {
            p.name = trimmed;
            return true;
        }
    }
    return false;
}

bool UpdateLoadoutPresetSlots(AppConfig& cfg, const std::string& preset_id, const std::array<std::string, 4>& slots) {
    EnsureLoadoutPresetsInitialized(cfg);
    for (auto& p : cfg.loadout_presets) {
        if (p.id == preset_id) {
            p.slots = slots;
            return true;
        }
    }
    return false;
}

bool DeleteLoadoutPreset(AppConfig& cfg, const std::string& preset_id) {
    EnsureLoadoutPresetsInitialized(cfg);
    if (cfg.loadout_presets.size() <= 1) return false;
    auto it = std::find_if(cfg.loadout_presets.begin(), cfg.loadout_presets.end(),
                           [&](const LoadoutPreset& p) { return p.id == preset_id; });
    if (it == cfg.loadout_presets.end()) return false;
    cfg.loadout_presets.erase(it);
    if (cfg.active_loadout_preset_id == preset_id) {
        cfg.active_loadout_preset_id = cfg.loadout_presets.front().id;
    }
    return true;
}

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
    trimmed = TruncateUtf8Safe(trimmed, 48);
    if (trimmed.empty()) {
        trimmed = IsEnglish(cfg.language)
                      ? ("Profile " + std::to_string(cfg.profiles.size() + 1))
                      : ("预设 " + std::to_string(cfg.profiles.size() + 1));
    }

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
    trimmed = TruncateUtf8Safe(trimmed, 48);
    if (trimmed.empty()) return false;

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
    EnsureLoadoutPresetsInitialized(cfg);
    return cfg;
}

nlohmann::json ConfigToJson(const AppConfig& cfg) {
    AppConfig synced = cfg;
    SyncActiveFieldsToProfile(synced);
    EnsureLoadoutPresetsInitialized(synced);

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

    nlohmann::json loadout_presets_arr = nlohmann::json::array();
    for (const auto& lp : synced.loadout_presets) {
        loadout_presets_arr.push_back(LoadoutPresetToJson(lp));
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
        {"auto_check_updates_on_start", synced.auto_check_updates_on_start},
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
        {"gamepad", GamepadToJson(synced.gamepad)},
        {"loadout_slots", std::move(loadout_arr)},
        {"custom_slots", std::move(custom_arr)},
        {"loadout_scan_hotkey_vk", synced.loadout_scan_hotkey_vk},
        {"loadout_equip_hotkey_vk", synced.loadout_equip_hotkey_vk},
        {"loadout_equip_step_delay_ms", synced.loadout_equip_step_delay_ms},
        {"loadout_equip_debug_captures", synced.loadout_equip_debug_captures},
        {"active_loadout_preset_id", synced.active_loadout_preset_id},
        {"loadout_presets", std::move(loadout_presets_arr)},
        {"loadout_anchor_rect", {
            {"x", synced.loadout_anchor_rect.x},
            {"y", synced.loadout_anchor_rect.y},
            {"w", synced.loadout_anchor_rect.w},
            {"h", synced.loadout_anchor_rect.h},
            {"ref_w", synced.loadout_anchor_rect.ref_w},
            {"ref_h", synced.loadout_anchor_rect.ref_h},
        }},
        {"active_profile_id", synced.active_profile_id},
        {"profiles", std::move(profiles_arr)},
    };
}

void ConfigFromJson(const nlohmann::json& j, AppConfig& cfg) {
    if (!j.is_object()) return;

    const std::string prev_active_id = cfg.active_profile_id;
    const bool has_profile_scoped_top_fields =
        j.contains("wheel_source_mode") || j.contains("pin_mission_sectors") ||
        j.contains("loadout_slots") || j.contains("custom_slots") || j.contains("crosshair");

    // If switching active_profile_id without supplying a full profiles array, load the target profile FIRST
    // so untouched fields from the previous profile never overwrite the target profile when syncing partial overrides.
    const bool has_profiles_in_j =
        j.contains("profiles") && j["profiles"].is_array() && !j["profiles"].empty();
    if (!has_profiles_in_j && j.contains("active_profile_id") && j["active_profile_id"].is_string()) {
        const std::string early_next_id = j["active_profile_id"].get<std::string>();
        if (early_next_id != prev_active_id) {
            SwitchActiveProfile(cfg, early_next_id);
        }
    }

    if (j.contains("language") && j["language"].is_string()) {
        cfg.language = StringToLanguage(j["language"].get<std::string>());
    }

    if (j.contains("wheel_source_mode") && j["wheel_source_mode"].is_string()) {
        const std::string mode_str = j["wheel_source_mode"].get<std::string>();
        cfg.wheel_source_mode = (mode_str == "loadout_4_plus_6")
                                    ? WheelSourceMode::Loadout4Plus6
                                    : WheelSourceMode::DynamicHud;
    }

    cfg.open_key_vk = JsonUint(j, "open_key_vk", cfg.open_key_vk);
    if (cfg.open_key_vk == 0 || cfg.open_key_vk == VK_LBUTTON || cfg.open_key_vk == VK_RBUTTON) {
        cfg.open_key_vk = VK_LCONTROL;
    }

    if (j.contains("open_key_behavior") && j["open_key_behavior"].is_string()) {
        const std::string beh = j["open_key_behavior"].get<std::string>();
        cfg.open_key_behavior = (beh == "toggle") ? OpenKeyBehavior::Toggle : OpenKeyBehavior::Hold;
    }

    const int tm = JsonInt(j, "trigger_mode", static_cast<int>(cfg.trigger_mode));
    if (tm >= 0 && tm <= static_cast<int>(TriggerMode::CustomKey)) {
        cfg.trigger_mode = static_cast<TriggerMode>(tm);
    }
    cfg.trigger_custom_vk = JsonUint(j, "trigger_custom_vk", cfg.trigger_custom_vk);
    if (cfg.trigger_custom_vk == 0 || cfg.trigger_custom_vk == VK_LBUTTON || cfg.trigger_custom_vk == VK_RBUTTON) {
        cfg.trigger_custom_vk = VK_SPACE;
    }

    const int dp = JsonInt(j, "direction_preset", static_cast<int>(cfg.direction_preset));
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
        cfg.dir_up_vk = JsonUint(j, "dir_up_vk", cfg.dir_up_vk);
        cfg.dir_down_vk = JsonUint(j, "dir_down_vk", cfg.dir_down_vk);
        cfg.dir_left_vk = JsonUint(j, "dir_left_vk", cfg.dir_left_vk);
        cfg.dir_right_vk = JsonUint(j, "dir_right_vk", cfg.dir_right_vk);
    }

    cfg.key_hold_ms = std::clamp(JsonInt(j, "key_hold_ms", cfg.key_hold_ms), 12, 150);
    cfg.key_gap_ms = std::clamp(JsonInt(j, "key_gap_ms", cfg.key_gap_ms), 12, 150);
    cfg.post_open_delay_ms = std::clamp(JsonInt(j, "post_open_delay_ms", cfg.post_open_delay_ms), 15, 200);
    cfg.hud_settle_delay_ms = std::clamp(JsonInt(j, "hud_settle_delay_ms", cfg.hud_settle_delay_ms), 50, 500);

    cfg.only_in_game = JsonBool(j, "only_in_game", cfg.only_in_game);
    cfg.hud_always_visible_poll = JsonBool(j, "hud_always_visible_poll", cfg.hud_always_visible_poll);
    cfg.pin_mission_sectors = JsonBool(j, "pin_mission_sectors", cfg.pin_mission_sectors);
    cfg.auto_sync_wiki_on_start = JsonBool(j, "auto_sync_wiki_on_start", cfg.auto_sync_wiki_on_start);
    cfg.auto_check_updates_on_start = JsonBool(j, "auto_check_updates_on_start", cfg.auto_check_updates_on_start);
    cfg.debug_save_hud_captures = JsonBool(j, "debug_save_hud_captures", cfg.debug_save_hud_captures);
    cfg.enable_file_logging = JsonBool(j, "enable_file_logging", cfg.enable_file_logging);
    if (j.contains("capture_backend") && j["capture_backend"].is_string()) {
        cfg.capture_backend = StringToCaptureBackend(j["capture_backend"].get<std::string>());
    }

    cfg.wheel_deadzone_px = std::clamp(JsonFloat(j, "wheel_deadzone_px", cfg.wheel_deadzone_px), 10.0f, 120.0f);
    cfg.wheel_max_radius_px = std::clamp(JsonFloat(j, "wheel_max_radius_px", cfg.wheel_max_radius_px),
                                         cfg.wheel_deadzone_px + 20.0f, 280.0f);
    cfg.wheel_mouse_sensitivity = std::clamp(JsonFloat(j, "wheel_mouse_sensitivity", cfg.wheel_mouse_sensitivity), 0.20f, 2.00f);
    cfg.wheel_scale = std::clamp(JsonFloat(j, "wheel_scale", cfg.wheel_scale), 0.65f, 1.60f);
    cfg.wheel_opacity = std::clamp(JsonFloat(j, "wheel_opacity", cfg.wheel_opacity), 0.35f, 1.00f);

    cfg.repeat_last_hotkey_vk = JsonUint(j, "repeat_last_hotkey_vk", cfg.repeat_last_hotkey_vk);
    if (j.contains("crosshair") && j["crosshair"].is_object()) {
        CrosshairFromJson(j["crosshair"], cfg.crosshair);
    }
    if (j.contains("gamepad") && j["gamepad"].is_object()) {
        GamepadFromJson(j["gamepad"], cfg.gamepad);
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
            cfg.custom_slots[i].stratagem_id = JsonString(arr[i], "stratagem_id", cfg.custom_slots[i].stratagem_id);
            cfg.custom_slots[i].hotkey_vk = JsonUint(arr[i], "hotkey_vk", cfg.custom_slots[i].hotkey_vk);
            cfg.custom_slots[i].hotkey_enabled = JsonBool(arr[i], "hotkey_enabled", cfg.custom_slots[i].hotkey_enabled);
        }
    }

    cfg.loadout_scan_hotkey_vk = JsonUint(j, "loadout_scan_hotkey_vk", cfg.loadout_scan_hotkey_vk);
    if (j.contains("loadout_equip_hotkey_vk") && j["loadout_equip_hotkey_vk"].is_number_integer()) {
        const int64_t vk = j["loadout_equip_hotkey_vk"].get<int64_t>();
        if (vk >= 0 && vk <= 0xFF) {
            cfg.loadout_equip_hotkey_vk = static_cast<UINT>(vk);
        }
    }
    if (j.contains("loadout_equip_step_delay_ms") && j["loadout_equip_step_delay_ms"].is_number()) {
        const double raw_ms = j["loadout_equip_step_delay_ms"].get<double>();
        if (std::isfinite(raw_ms)) {
            cfg.loadout_equip_step_delay_ms = static_cast<int>(
                std::lround(std::clamp(raw_ms, 80.0, 500.0)));
        }
    }
    cfg.loadout_equip_step_delay_ms = std::clamp(cfg.loadout_equip_step_delay_ms, 80, 500);
    if (j.contains("loadout_equip_debug_captures") && j["loadout_equip_debug_captures"].is_boolean()) {
        cfg.loadout_equip_debug_captures = j["loadout_equip_debug_captures"].get<bool>();
    }
    if (j.contains("loadout_presets") && j["loadout_presets"].is_array() && !j["loadout_presets"].empty()) {
        std::vector<LoadoutPreset> parsed_lp;
        for (const auto& lpj : j["loadout_presets"]) {
            if (!lpj.is_object()) continue;
            LoadoutPreset lp = LoadoutPresetFromJson(lpj);
            if (!lp.id.empty() && !lp.name.empty()) {
                const bool dup = std::any_of(parsed_lp.begin(), parsed_lp.end(),
                                             [&](const LoadoutPreset& e) { return e.id == lp.id; });
                if (!dup) parsed_lp.push_back(std::move(lp));
            }
        }
        if (!parsed_lp.empty()) {
            cfg.loadout_presets = std::move(parsed_lp);
        }
    }
    if (j.contains("active_loadout_preset_id") && j["active_loadout_preset_id"].is_string()) {
        cfg.active_loadout_preset_id = j["active_loadout_preset_id"].get<std::string>();
    }
    EnsureLoadoutPresetsInitialized(cfg);
    if (j.contains("loadout_anchor_rect") && j["loadout_anchor_rect"].is_object()) {
        const auto& r = j["loadout_anchor_rect"];
        cfg.loadout_anchor_rect.x = JsonInt(r, "x", 0);
        cfg.loadout_anchor_rect.y = JsonInt(r, "y", 0);
        cfg.loadout_anchor_rect.w = JsonInt(r, "w", 0);
        cfg.loadout_anchor_rect.h = JsonInt(r, "h", 0);
        cfg.loadout_anchor_rect.ref_w = JsonInt(r, "ref_w", 0);
        cfg.loadout_anchor_rect.ref_h = JsonInt(r, "ref_h", 0);
    }

    bool has_profiles_array = false;
    if (j.contains("profiles") && j["profiles"].is_array() && !j["profiles"].empty()) {
        std::vector<ConfigProfile> parsed;
        const ConfigProfile clean_base{};
        for (const auto& pj : j["profiles"]) {
            if (!pj.is_object()) continue;
            ConfigProfile p = ProfileFromJson(pj, clean_base);
            if (!p.id.empty() && !p.name.empty()) {
                bool dup = std::any_of(parsed.begin(), parsed.end(),
                                       [&](const ConfigProfile& e) { return e.id == p.id; });
                if (!dup) parsed.push_back(std::move(p));
            }
        }
        if (!parsed.empty()) {
            cfg.profiles = std::move(parsed);
            has_profiles_array = true;
        }
    }

    bool active_id_provided = false;
    std::string next_active_id = prev_active_id;
    if (j.contains("active_profile_id") && j["active_profile_id"].is_string()) {
        active_id_provided = true;
        next_active_id = j["active_profile_id"].get<std::string>();
    }
    const bool active_id_changed = active_id_provided && (next_active_id != prev_active_id);

    if (active_id_changed && has_profiles_array) {
        // Active profile changed alongside a profiles array: load the newly selected profile
        // rather than clobbering it with stale top-level fields.
        cfg.active_profile_id = next_active_id;
        EnsureProfilesInitialized(cfg);
        auto it = std::find_if(cfg.profiles.begin(), cfg.profiles.end(),
                               [&](const ConfigProfile& p) { return p.id == cfg.active_profile_id; });
        if (it != cfg.profiles.end()) {
            CopyProfileToActive(*it, cfg);
        }
    } else if (active_id_changed && !has_profiles_array) {
        EnsureProfilesInitialized(cfg);
        auto it = std::find_if(cfg.profiles.begin(), cfg.profiles.end(),
                               [&](const ConfigProfile& p) { return p.id == next_active_id; });
        if (it != cfg.profiles.end()) {
            cfg.active_profile_id = it->id;
            if (!has_profile_scoped_top_fields) {
                CopyProfileToActive(*it, cfg);
            } else {
                SyncActiveFieldsToProfile(cfg);
            }
        } else {
            cfg.active_profile_id = next_active_id;
            EnsureProfilesInitialized(cfg);
            if (has_profile_scoped_top_fields) {
                SyncActiveFieldsToProfile(cfg);
            }
        }
    } else {
        if (active_id_provided) {
            cfg.active_profile_id = next_active_id;
        }
        EnsureProfilesInitialized(cfg);
        if (!has_profiles_array || has_profile_scoped_top_fields) {
            // Migrating legacy config (no profiles array) or editing active fields.
            SyncActiveFieldsToProfile(cfg);
        } else {
            auto it = std::find_if(cfg.profiles.begin(), cfg.profiles.end(),
                                   [&](const ConfigProfile& p) { return p.id == cfg.active_profile_id; });
            if (it != cfg.profiles.end()) {
                CopyProfileToActive(*it, cfg);
            }
        }
    }
}

bool LoadConfigFile(const std::filesystem::path& path,
                    AppConfig& cfg,
                    std::string& err_out,
                    bool* out_file_missing) {
    cfg = DefaultConfig();
    if (out_file_missing) *out_file_missing = false;

    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (!ec && !exists) {
        if (out_file_missing) *out_file_missing = true;
        err_out = "Config file not found, using defaults: " + WideToUtf8(path.wstring());
        return false;
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        err_out = "Cannot open existing config file: " + WideToUtf8(path.wstring());
        return false;
    }
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (!j.is_object()) {
            throw std::runtime_error("Config root JSON value is not an object");
        }
        ConfigFromJson(j, cfg);
        return true;
    } catch (const std::exception& ex) {
        ifs.close();
        const std::wstring bak_path = path.wstring() + L".corrupt.bak";
        const bool backed_up = CopyFileW(path.c_str(), bak_path.c_str(), FALSE) != FALSE;
        cfg = DefaultConfig();
        err_out = std::string("Config JSON error (") + WideToUtf8(path.wstring()) + "): " + ex.what();
        if (backed_up) {
            err_out += " — backed up corrupt config to " + WideToUtf8(bak_path);
        } else {
            err_out += " — failed to back up corrupt config (Win32 error " + std::to_string(GetLastError()) + ")";
        }
        return false;
    }
}

bool SaveConfigFile(const std::filesystem::path& path, const AppConfig& cfg, std::string& err_out) {
    std::error_code ec;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    const std::wstring tmp = path.wstring() + L".tmp";
    {
        std::ofstream ofs(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
        if (!ofs) {
            err_out = "Cannot open temp config file for writing: " + WideToUtf8(tmp);
            return false;
        }
        ofs << ConfigToJson(cfg).dump(2);
        ofs.flush();
        if (!ofs.good()) {
            err_out = "Failed writing config file: " + WideToUtf8(tmp);
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD gle = GetLastError();
        err_out = "Failed replacing config file " + WideToUtf8(path.wstring()) +
                  " (Win32 error " + std::to_string(gle) + ")";
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

}  // namespace hd2
