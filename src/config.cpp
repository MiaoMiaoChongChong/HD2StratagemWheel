#include "config.hpp"

#include <algorithm>
#include <fstream>

namespace hd2 {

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
        {"language", LanguageToString(cfg.language)},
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
        {"debug_save_hud_captures", cfg.debug_save_hud_captures},
        {"enable_file_logging", cfg.enable_file_logging},
        {"capture_backend", CaptureBackendToString(cfg.capture_backend)},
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
    cfg.auto_sync_wiki_on_start = j.value("auto_sync_wiki_on_start", cfg.auto_sync_wiki_on_start);
    cfg.debug_save_hud_captures = j.value("debug_save_hud_captures", cfg.debug_save_hud_captures);
    cfg.enable_file_logging = j.value("enable_file_logging", cfg.enable_file_logging);
    if (j.contains("capture_backend") && j["capture_backend"].is_string()) {
        cfg.capture_backend = StringToCaptureBackend(j["capture_backend"].get<std::string>());
    }

    cfg.wheel_deadzone_px = std::clamp(j.value("wheel_deadzone_px", cfg.wheel_deadzone_px), 10.0f, 120.0f);
    cfg.wheel_max_radius_px = std::clamp(j.value("wheel_max_radius_px", cfg.wheel_max_radius_px),
                                         cfg.wheel_deadzone_px + 20.0f, 280.0f);
    cfg.wheel_scale = std::clamp(j.value("wheel_scale", cfg.wheel_scale), 0.65f, 1.60f);
    cfg.wheel_opacity = std::clamp(j.value("wheel_opacity", cfg.wheel_opacity), 0.35f, 1.00f);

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
