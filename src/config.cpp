#include "config.hpp"

#include <algorithm>
#include <fstream>

namespace hd2 {

AppConfig DefaultConfig() {
    AppConfig cfg{};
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
    return cfg;
}

nlohmann::json ConfigToJson(const AppConfig& cfg) {
    nlohmann::json loadout_arr = nlohmann::json::array();
    for (const auto& s : cfg.loadout_slots) loadout_arr.push_back(s);

    nlohmann::json custom_arr = nlohmann::json::array();
    for (const auto& cs : cfg.custom_slots) {
        custom_arr.push_back({
            {"stratagem_id", cs.stratagem_id},
            {"hotkey_vk", cs.hotkey_vk},
            {"hotkey_enabled", cs.hotkey_enabled},
        });
    }

    return nlohmann::json{
        {"schema_version", 1},
        {"wheel_source_mode", cfg.wheel_source_mode == WheelSourceMode::Loadout4Plus6 ? "loadout_4_plus_6" : "dynamic_hud"},
        {"open_key_vk", cfg.open_key_vk},
        {"open_key_behavior", cfg.open_key_behavior == OpenKeyBehavior::Toggle ? "toggle" : "hold"},
        {"trigger_mode", static_cast<int>(cfg.trigger_mode)},
        {"trigger_custom_vk", cfg.trigger_custom_vk},
        {"direction_preset", static_cast<int>(cfg.direction_preset)},
        {"dir_up_vk", cfg.dir_up_vk},
        {"dir_down_vk", cfg.dir_down_vk},
        {"dir_left_vk", cfg.dir_left_vk},
        {"dir_right_vk", cfg.dir_right_vk},
        {"key_hold_ms", cfg.key_hold_ms},
        {"key_gap_ms", cfg.key_gap_ms},
        {"post_open_delay_ms", cfg.post_open_delay_ms},
        {"hud_settle_delay_ms", cfg.hud_settle_delay_ms},
        {"only_in_game", cfg.only_in_game},
        {"hud_always_visible_poll", cfg.hud_always_visible_poll},
        {"auto_sync_wiki_on_start", cfg.auto_sync_wiki_on_start},
        {"debug_log_enabled", cfg.debug_log_enabled},
        {"wheel_deadzone_px", cfg.wheel_deadzone_px},
        {"wheel_max_radius_px", cfg.wheel_max_radius_px},
        {"wheel_scale", cfg.wheel_scale},
        {"wheel_opacity", cfg.wheel_opacity},
        {"loadout_slots", std::move(loadout_arr)},
        {"custom_slots", std::move(custom_arr)},
        {"loadout_scan_hotkey_vk", cfg.loadout_scan_hotkey_vk},
        {"loadout_anchor_rect", {
            {"x", cfg.loadout_anchor_rect.x},
            {"y", cfg.loadout_anchor_rect.y},
            {"w", cfg.loadout_anchor_rect.w},
            {"h", cfg.loadout_anchor_rect.h},
        }},
    };
}

namespace {

template <typename T>
T SafeJsonValue(const nlohmann::json& j, const char* key, const T& fallback) {
    auto it = j.find(key);
    if (it == j.end() || it->is_null()) return fallback;
    try {
        return it->get<T>();
    } catch (...) {
        return fallback;
    }
}

}  // namespace

void ConfigFromJson(const nlohmann::json& j, AppConfig& cfg) {
    if (!j.is_object()) return;

    const std::string mode_str = SafeJsonValue<std::string>(j, "wheel_source_mode", "dynamic_hud");
    cfg.wheel_source_mode = (mode_str == "loadout_4_plus_6")
                                ? WheelSourceMode::Loadout4Plus6
                                : WheelSourceMode::DynamicHud;

    cfg.open_key_vk = SafeJsonValue<UINT>(j, "open_key_vk", cfg.open_key_vk);
    if (cfg.open_key_vk == 0) cfg.open_key_vk = VK_LCONTROL;

    const std::string beh = SafeJsonValue<std::string>(j, "open_key_behavior", "hold");
    cfg.open_key_behavior = (beh == "toggle") ? OpenKeyBehavior::Toggle : OpenKeyBehavior::Hold;

    const int tm = SafeJsonValue<int>(j, "trigger_mode", static_cast<int>(cfg.trigger_mode));
    if (tm >= 0 && tm <= static_cast<int>(TriggerMode::CustomKey)) {
        cfg.trigger_mode = static_cast<TriggerMode>(tm);
    }
    cfg.trigger_custom_vk = SafeJsonValue<UINT>(j, "trigger_custom_vk", cfg.trigger_custom_vk);

    const int dp = SafeJsonValue<int>(j, "direction_preset", static_cast<int>(cfg.direction_preset));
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
        cfg.dir_up_vk = SafeJsonValue<UINT>(j, "dir_up_vk", cfg.dir_up_vk);
        cfg.dir_down_vk = SafeJsonValue<UINT>(j, "dir_down_vk", cfg.dir_down_vk);
        cfg.dir_left_vk = SafeJsonValue<UINT>(j, "dir_left_vk", cfg.dir_left_vk);
        cfg.dir_right_vk = SafeJsonValue<UINT>(j, "dir_right_vk", cfg.dir_right_vk);
    }

    cfg.key_hold_ms = std::clamp(SafeJsonValue<int>(j, "key_hold_ms", cfg.key_hold_ms), 12, 150);
    cfg.key_gap_ms = std::clamp(SafeJsonValue<int>(j, "key_gap_ms", cfg.key_gap_ms), 12, 150);
    cfg.post_open_delay_ms = std::clamp(SafeJsonValue<int>(j, "post_open_delay_ms", cfg.post_open_delay_ms), 15, 200);
    cfg.hud_settle_delay_ms = std::clamp(SafeJsonValue<int>(j, "hud_settle_delay_ms", cfg.hud_settle_delay_ms), 50, 500);

    cfg.only_in_game = SafeJsonValue<bool>(j, "only_in_game", cfg.only_in_game);
    cfg.hud_always_visible_poll = SafeJsonValue<bool>(j, "hud_always_visible_poll", cfg.hud_always_visible_poll);
    cfg.auto_sync_wiki_on_start = SafeJsonValue<bool>(j, "auto_sync_wiki_on_start", cfg.auto_sync_wiki_on_start);
    cfg.debug_log_enabled = SafeJsonValue<bool>(j, "debug_log_enabled", cfg.debug_log_enabled);

    const float dz = SafeJsonValue<float>(j, "wheel_deadzone_px", cfg.wheel_deadzone_px);
    cfg.wheel_deadzone_px = std::isfinite(dz) ? std::clamp(dz, 10.0f, 120.0f) : 30.0f;
    const float mr = SafeJsonValue<float>(j, "wheel_max_radius_px", cfg.wheel_max_radius_px);
    cfg.wheel_max_radius_px = std::isfinite(mr) ? std::clamp(mr, cfg.wheel_deadzone_px + 20.0f, 280.0f) : 128.0f;
    const float sc = SafeJsonValue<float>(j, "wheel_scale", cfg.wheel_scale);
    cfg.wheel_scale = std::isfinite(sc) ? std::clamp(sc, 0.65f, 1.60f) : 1.0f;
    const float op = SafeJsonValue<float>(j, "wheel_opacity", cfg.wheel_opacity);
    cfg.wheel_opacity = std::isfinite(op) ? std::clamp(op, 0.35f, 1.00f) : 0.88f;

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
            cfg.custom_slots[i].stratagem_id =
                SafeJsonValue<std::string>(arr[i], "stratagem_id", cfg.custom_slots[i].stratagem_id);
            cfg.custom_slots[i].hotkey_vk =
                SafeJsonValue<UINT>(arr[i], "hotkey_vk", cfg.custom_slots[i].hotkey_vk);
            cfg.custom_slots[i].hotkey_enabled =
                SafeJsonValue<bool>(arr[i], "hotkey_enabled", cfg.custom_slots[i].hotkey_enabled);
        }
    }

    cfg.loadout_scan_hotkey_vk = SafeJsonValue<UINT>(j, "loadout_scan_hotkey_vk", cfg.loadout_scan_hotkey_vk);
    if (j.contains("loadout_anchor_rect") && j["loadout_anchor_rect"].is_object()) {
        const auto& r = j["loadout_anchor_rect"];
        cfg.loadout_anchor_rect.x = std::clamp(SafeJsonValue<int>(r, "x", 0), -16384, 16384);
        cfg.loadout_anchor_rect.y = std::clamp(SafeJsonValue<int>(r, "y", 0), -16384, 16384);
        cfg.loadout_anchor_rect.w = std::clamp(SafeJsonValue<int>(r, "w", 0), 0, 8192);
        cfg.loadout_anchor_rect.h = std::clamp(SafeJsonValue<int>(r, "h", 0), 0, 8192);
    }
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
        ofs << ConfigToJson(cfg).dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
        if (!ofs.good()) {
            ofs.close();
            DeleteFileW(tmp.c_str());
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
