#include "capture.hpp"
#include "config.hpp"
#include "gamepad_engine.hpp"
#include "hd2_settings.hpp"
#include "hud_cooldown_reader.hpp"
#include "hud_recognizer.hpp"
#include "hud_scan_service.hpp"
#include "input_engine.hpp"
#include "loadout_auto_equip.hpp"
#include "loadout_picker_overlay.hpp"
#include "loadout_recognizer.hpp"
#include "stratagem_db.hpp"
#include "types.hpp"
#include "updater.hpp"
#include "version.hpp"
#include "wiki_icon_fetcher.hpp"

#include <nlohmann/json.hpp>
#include <objbase.h>
#include <windows.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

int g_failed = 0;
int g_passed = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::cerr << "[FAIL] " << (msg) << " (line " << __LINE__ << ")\n"; \
            ++g_failed;                                                       \
        } else {                                                              \
            ++g_passed;                                                       \
        }                                                                     \
    } while (0)

std::filesystem::path FindRepoRoot() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    auto dir = std::filesystem::path(buf).parent_path();
    for (int i = 0; i < 4; ++i) {
        if (std::filesystem::exists(dir / L"data" / L"stratagems.json") &&
            std::filesystem::exists(dir / L"probe" / L"regression_samples")) {
            return dir;
        }
        dir = dir.parent_path();
    }
    return std::filesystem::current_path();
}

void TestUtf8AndConfig() {
    std::cout << "--- TestUtf8AndConfig ---\n";
    hd2::AppConfig cfg = hd2::DefaultConfig();
    const std::string long_zh = "自动化测试机器人反器材狙击手超长配置预设名称测试ABCD";
    const std::string id = hd2::CreateProfileFromActive(cfg, long_zh);
    CHECK(!id.empty(), "CreateProfileFromActive returns non-empty id");

    bool dump_ok = false;
    try {
        const std::string dumped = hd2::ConfigToJson(cfg).dump(2);
        dump_ok = !dumped.empty();
    } catch (...) {
        dump_ok = false;
    }
    CHECK(dump_ok, "Long Chinese profile name serializes as valid UTF-8 JSON without throwing");

    // Rename test with mixed 1-byte + 3-byte boundary at byte 48
    const std::string boundary_zh = "a" + std::string("一二三四五六七八九十甲乙丙丁戊己庚辛");
    CHECK(hd2::RenameProfile(cfg, id, boundary_zh), "RenameProfile succeeds");
    bool rename_dump_ok = false;
    try {
        const std::string dumped = hd2::ConfigToJson(cfg).dump(2);
        rename_dump_ok = !dumped.empty();
    } catch (...) {
        rename_dump_ok = false;
    }
    CHECK(rename_dump_ok, "Renamed boundary Chinese profile serializes without throwing");

    // A save sent immediately after a rename carries only the active form's fields.
    auto form = hd2::ConfigToJson(cfg);
    form.erase("profiles");
    form["open_key_vk"] = 'X';
    form["pin_mission_sectors"] = true;
    CHECK(hd2::RenameProfile(cfg, id, "Renamed"), "Rename while a form draft is pending");
    hd2::ConfigFromJson(form, cfg);
    const auto profile = std::find_if(cfg.profiles.begin(), cfg.profiles.end(),
                                      [&](const auto& p) { return p.id == id; });
    CHECK(cfg.open_key_vk == 'X' && profile != cfg.profiles.end() && profile->name == "Renamed" &&
              profile->pin_mission_sectors,
          "Saving a draft keeps the latest profile name and applies the edited settings");

    // Corrupt config backup test
    const auto tmp_dir = std::filesystem::temp_directory_path() / L"hd2_test_cfg";
    std::error_code ec;
    std::filesystem::create_directories(tmp_dir, ec);
    const auto corrupt_path = tmp_dir / L"config.json";
    const auto bak_path = std::filesystem::path(corrupt_path.wstring() + L".corrupt.bak");
    std::filesystem::remove(corrupt_path, ec);
    std::filesystem::remove(bak_path, ec);

    {
        hd2::AppConfig missing_cfg = hd2::DefaultConfig();
        std::string err;
        bool missing = false;
        CHECK(!hd2::LoadConfigFile(corrupt_path, missing_cfg, err, &missing), "Missing config returns false");
        CHECK(missing, "Missing config sets out_file_missing = true");
    }

    {
        std::ofstream ofs(corrupt_path, std::ios::binary | std::ios::trunc);
        ofs << "{ corrupt json !!!";
    }
    {
        hd2::AppConfig bad_cfg = hd2::DefaultConfig();
        std::string err;
        bool missing = true;
        CHECK(!hd2::LoadConfigFile(corrupt_path, bad_cfg, err, &missing), "Corrupt config returns false");
        CHECK(!missing, "Corrupt config sets out_file_missing = false");
        CHECK(std::filesystem::exists(bak_path, ec), "Corrupt config backed up to .corrupt.bak");
    }

    // Partial JSON preserves existing fields
    {
        hd2::AppConfig partial_cfg = hd2::DefaultConfig();
        partial_cfg.wheel_source_mode = hd2::WheelSourceMode::Loadout4Plus6;
        partial_cfg.open_key_behavior = hd2::OpenKeyBehavior::Toggle;
        nlohmann::json partial = {{"wheel_scale", 1.25}};
        hd2::ConfigFromJson(partial, partial_cfg);
        CHECK(partial_cfg.wheel_source_mode == hd2::WheelSourceMode::Loadout4Plus6,
              "Partial JSON preserves wheel_source_mode");
        CHECK(partial_cfg.open_key_behavior == hd2::OpenKeyBehavior::Toggle,
              "Partial JSON preserves open_key_behavior");
        CHECK(std::fabs(partial_cfg.wheel_scale - 1.25f) < 0.01f, "Partial JSON updates wheel_scale");
    }

    // Round-trip save & load with RectI resolution
    {
        hd2::AppConfig save_cfg = hd2::DefaultConfig();
        save_cfg.loadout_anchor_rect = {100, 200, 64, 64, 3840, 2160};
        std::string err;
        CHECK(hd2::SaveConfigFile(corrupt_path, save_cfg, err), "SaveConfigFile atomic write succeeds");
        hd2::AppConfig loaded_cfg = hd2::DefaultConfig();
        CHECK(hd2::LoadConfigFile(corrupt_path, loaded_cfg, err), "LoadConfigFile succeeds");
        CHECK(loaded_cfg.loadout_anchor_rect.ref_w == 3840 && loaded_cfg.loadout_anchor_rect.ref_h == 2160,
              "RectI ref_w/ref_h round-trips cleanly");
        CHECK(loaded_cfg.loadout_anchor_rect.MatchesResolution(3840, 2160), "MatchesResolution true on 4K");
        CHECK(!loaded_cfg.loadout_anchor_rect.MatchesResolution(2560, 1440), "MatchesResolution false on 1440p");
    }

    std::filesystem::remove_all(tmp_dir, ec);
}

void TestDatabase(const std::filesystem::path& repo_root, hd2::StratagemDatabase& db) {
    std::cout << "--- TestDatabase ---\n";
    std::string err;
    CHECK(db.LoadFromFile(repo_root / L"data" / L"stratagems.json", err), "Load data/stratagems.json");
    CHECK(db.Entries().size() >= 118, "Stratagem DB has >= 118 entries");

    std::unordered_set<std::string> seen_ids;
    int dup_ids = 0;
    int missing_zh = 0;
    for (const auto& e : db.Entries()) {
        if (!seen_ids.insert(e.id).second) ++dup_ids;
        if (e.name_zh.empty()) ++missing_zh;
    }
    CHECK(dup_ids == 0, "Zero duplicate IDs in stratagems.json");
    CHECK(missing_zh == 0, "Zero missing Chinese names in stratagems.json");

    auto check_yellow = [&](const char* id) {
        const auto* e = db.FindById(id);
        CHECK(e != nullptr, std::string("Found entry ") + id);
        if (e) CHECK(e->color == hd2::StratagemColor::Yellow, std::string(id) + " is Yellow");
    };
    check_yellow("sos_beacon");
    check_yellow("tectonic_drill");
    check_yellow("activate_e_711_extraction_drill");
    check_yellow("dark_fluid_vessel");
    check_yellow("tactical_video_camera");
    check_yellow("buzzard_rearm");
    for (const auto* id : {"buzzard_mini_nuke_strike", "buzzard_napalm_barrage", "eagle_strafing_run"}) {
        const auto* e = db.FindById(id);
        CHECK(e && hd2::IsAirSupportStratagem(e->id, e->color) && !e->name_zh.empty(),
              std::string("Seed DB includes localized air support: ") + id);
    }

    // Verify LRUUU matches upload_data first
    {
        const auto code = hd2::StringToCode("LRUUU");
        std::vector<hd2::HudSlotObservation> slots(code.size());
        for (size_t i = 0; i < code.size(); ++i) {
            slots[i].valid = true;
            slots[i].strong = true;
            slots[i].crisp = true;
            slots[i].best_dir = code[i];
            slots[i].dir_scores.fill(0.0f);
            slots[i].dir_scores[static_cast<int>(code[i])] = 0.95f;
        }
        const auto m = db.MatchHudSlots(slots, hd2::StratagemColor::Yellow, true);
        CHECK(m.matched && m.entry && m.entry->id == "upload_data",
              "LRUUU matches upload_data (上传数据) before link_hellpods_to_destroyer");
    }

    // Regression test for margin=1.0f single-candidate bypass bug:
    // Use an 8-arrow code (unique length with few entries) with poor scores (0.40 avg).
    {
        const auto code = hd2::StringToCode("DULDURDU");  // Hellbomb
        std::vector<hd2::HudSlotObservation> slots(code.size());
        for (size_t i = 0; i < code.size(); ++i) {
            slots[i].valid = true;
            slots[i].strong = (i < 2);  // 2 weak-ish strong flags, low overall average
            slots[i].crisp = false;
            slots[i].best_dir = (i == 0) ? hd2::Direction::Up : code[i];  // 1 diff so fuzzy path runs
            slots[i].dir_scores.fill(0.10f);
            slots[i].dir_scores[static_cast<int>(code[i])] = 0.42f;
        }
        const auto m = db.MatchHudSlots(slots, hd2::StratagemColor::Yellow, true);
        CHECK(!m.matched, "Low-score single-candidate fuzzy match (0.42 avg) is rejected");
    }

    // MergeWikiCargoJson abort invariant (<20 rows must not mutate entries_)
    {
        hd2::StratagemDatabase copy = db;
        const size_t before = copy.Entries().size();
        const auto r = copy.MergeWikiCargoJson(R"({"cargoquery":[{"title":{"name":"Tiny","codes":"Stratagem_Arrow_Up.svg Stratagem_Arrow_Down.svg"}}]})");
        CHECK(!r.ok, "MergeWikiCargoJson fails on <20 rows");
        CHECK(copy.Entries().size() == before, "MergeWikiCargoJson abort does not mutate entries_");
    }

    // PreserveCustomEntriesFrom test
    {
        hd2::StratagemDatabase synced = db;
        hd2::StratagemDatabase live = db;
        hd2::StratagemEntry custom{};
        custom.name_zh = "测试自定义战备";
        custom.name_en = "Test Custom Stratagem";
        custom.code = hd2::StringToCode("UDLRUD");
        custom.color = hd2::StratagemColor::Red;
        custom.source = "custom";
        live.UpsertCustom(custom);
        CHECK(live.FindById("test_custom_stratagem") != nullptr, "Custom entry added to live DB");
        synced.PreserveCustomEntriesFrom(live);
        CHECK(synced.FindById("test_custom_stratagem") != nullptr,
              "PreserveCustomEntriesFrom retains mid-sync custom stratagem");
    }

    {
        auto live = db;
        const auto original_count = live.Entries().size();
        hd2::StratagemEntry local{};
        local.name_en = "Reinforce";
        local.code = hd2::StringToCode("RRLR");
        live.UpsertCustom(local);
        const std::string custom_id = live.Entries().back().id;
        const auto* wiki = live.FindById("reinforce");
        CHECK(live.Entries().size() == original_count + 1 && custom_id != "reinforce" &&
                  wiki && wiki->source == "wiki" && hd2::CodeToString(wiki->code) == "UDRLU",
              "New custom entry with a Wiki name cannot replace Reinforce");
        CHECK(live.DeleteCustom(custom_id) && live.FindById("reinforce") && !live.DeleteCustom("reinforce"),
              "Deleting the same-name custom entry leaves Reinforce accessible");

        local.name_en = "测试甲1";
        live.UpsertCustom(local);
        const std::string first_id = live.Entries().back().id;
        local.name_en = "测试乙1";
        local.source = "hud_discovered";
        live.UpsertCustom(local);
        const std::string second_id = live.Entries().back().id;
        CHECK(first_id != second_id && live.FindById(first_id) && live.FindById(first_id)->name_en == "测试甲1" &&
                  live.Entries().back().source == "hud_discovered",
              "Different Chinese names with the same ASCII slug and code coexist");
        local.id = second_id;
        local.code = hd2::StringToCode("DRLU");
        live.UpsertCustom(local);
        CHECK(live.Entries().size() == original_count + 2 && live.FindById(second_id) &&
                  live.FindById(second_id)->code == local.code,
              "Explicit local ID edits the existing entry without changing its slot reference");
        local.id = "reinforce";
        live.UpsertCustom(local);
        CHECK(live.FindById("reinforce") && live.FindById("reinforce")->source == "wiki" &&
                  live.Entries().size() == original_count + 3,
              "Explicit Wiki ID cannot overwrite a Wiki entry");

        hd2::StratagemDatabase older;
        older.UpsertCustom(local);
        auto updated = db;
        updated.PreserveCustomEntriesFrom(older);
        CHECK(updated.Entries().size() == original_count + 1 && updated.FindById("reinforce") &&
                  updated.FindById("reinforce")->source == "wiki" && updated.Entries().back().code == local.code,
              "Merging legacy custom IDs that collide with a new Wiki row retains both entries");
    }
}

void TestHd2SettingsParser() {
    std::cout << "--- TestHd2SettingsParser ---\n";
    const std::string sample_excl =
        "borderless_fullscreen = false\n"
        "fullscreen = true\n"
        "hdr_enabled = true\n"
        "screen_resolution = [\n"
        "    3840\n"
        "    2160\n"
        "]\n"
        "ui_brightness = 400\n"
        "hud_scale = 0.85\n";
    const auto s1 = hd2::ParseHd2UserSettingsContent(sample_excl);
    CHECK(s1.found && s1.screen_w == 3840 && s1.screen_h == 2160, "Parsed 3840x2160 resolution");
    CHECK(s1.IsExclusiveFullscreen(), "Detected Exclusive Fullscreen");
    CHECK(s1.hdr_enabled && std::fabs(s1.hud_scale - 0.85f) < 0.01f, "Parsed HDR & hud_scale");

    const std::string sample_bl =
        "borderless_fullscreen = true\n"
        "fullscreen = true\n"
        "screen_resolution = [2560 1440]\n";
    const auto s2 = hd2::ParseHd2UserSettingsContent(sample_bl);
    CHECK(s2.found && !s2.IsExclusiveFullscreen() && s2.screen_w == 2560, "Borderless fullscreen OK");

    // Verify per-account saves\*_user_settings.config hud_scale merge (picks most recently modified valid file).
    const auto tmp_root = std::filesystem::temp_directory_path() / L"hd2_test_hd2_settings";
    std::error_code ec;
    std::filesystem::remove_all(tmp_root, ec);
    std::filesystem::create_directories(tmp_root / L"saves", ec);
    {
        std::ofstream(tmp_root / L"user_settings.config", std::ios::binary)
            << "borderless_fullscreen = true\n"
            << "hdr_enabled = true\n"
            << "screen_resolution = [3840 2160]\n";
        const auto old_save = tmp_root / L"saves" / L"1111aaaa_user_settings.config";
        const auto new_save = tmp_root / L"saves" / L"2222bbbb_user_settings.config";
        std::ofstream(old_save, std::ios::binary) << "hud_scale = 0.75\n";
        std::ofstream(new_save, std::ios::binary) << "hud_scale = 1.25\n";
        const auto now_ft = std::filesystem::file_time_type::clock::now();
        std::filesystem::last_write_time(old_save, now_ft - std::chrono::seconds(120), ec);
        std::filesystem::last_write_time(new_save, now_ft, ec);

        const auto merged = hd2::ReadHd2UserSettingsFromDir(tmp_root);
        CHECK(merged.found && merged.screen_w == 3840 && merged.screen_h == 2160 && merged.hdr_enabled,
              "ReadHd2UserSettingsFromDir preserves main display settings");
        CHECK(std::fabs(merged.hud_scale - 1.25f) < 0.01f,
              "ReadHd2UserSettingsFromDir reads hud_scale from newest saves\\*_user_settings.config");
    }

    // Verify 0-byte user_settings.config does not falsely report found=true.
    const auto empty_root = tmp_root / L"empty_case";
    std::filesystem::create_directories(empty_root, ec);
    {
        std::ofstream(empty_root / L"user_settings.config", std::ios::binary);
        const auto empty_cfg = hd2::ReadHd2UserSettingsFromDir(empty_root);
        CHECK(!empty_cfg.found && !empty_cfg.HasKeybindInfo(), "0-byte user_settings.config leaves found=false");
    }

    // Parse real Helldivers 2 input_settings.config structure (Arrows + default LCtrl omitted).
    {
        const std::string real_arrows = R"(
// This file is the input config save file.
// https://content.thehelldiversgame.com/help/inputs.md
settings = {
    mouse_acceleration = 0
}
Avatar = {
    Sprint = [
        {
            trigger = "Press"
            device_type = "Keyboard"
            input = "left shift"
            threshold = 0
            input_type = "Button"
            fixed_layout_id = 42
        }
    ]
}
Stratagem = {
    Up = [
        { trigger = "Press" device_type = "PadDS" input = "DUp" threshold = 0 input_type = "Button" }
        { trigger = "Press" device_type = "PadXBOX" input = "XboxUp" threshold = 0 input_type = "Button" }
        { trigger = "Press" device_type = "Keyboard" input = "up" threshold = 0.2 input_type = "Button" fixed_layout_id = 72 }
    ]
    Left = [
        { trigger = "Press" device_type = "Keyboard" input = "left" threshold = 0.2 input_type = "Button" fixed_layout_id = 75 }
    ]
    Down = [
        { trigger = "Press" device_type = "Keyboard" input = "down" threshold = 0.2 input_type = "Button" fixed_layout_id = 80 }
    ]
    Right = [
        { trigger = "Press" device_type = "Keyboard" input = "right" threshold = 0.2 input_type = "Button" fixed_layout_id = 77 }
    ]
}
CinematicCamera = {
    AddNewKeyframeAtFront = [
        { trigger = "Press" device_type = "Keyboard" input = "numpad 8" threshold = 0.2 input_type = "Button" fixed_layout_id = 72 }
    ]
}
)";
        const auto in = hd2::ParseHd2InputSettingsContent(real_arrows);
        CHECK(in.file_found, "Parsed real input_settings.config structure");
        CHECK(in.EffectiveDirectionPreset() == hd2::DirectionKeyPreset::Arrows,
              "Real Arrow-key config resolves to DirectionKeyPreset::Arrows");
        CHECK(in.dir_up_vk == VK_UP && in.dir_down_vk == VK_DOWN &&
                  in.dir_left_vk == VK_LEFT && in.dir_right_vk == VK_RIGHT,
              "Parsed all 4 Arrow direction VKs");
        CHECK(!in.open_key_from_file && in.open_key_vk == VK_LCONTROL &&
                  in.open_key_behavior == hd2::OpenKeyBehavior::Hold,
              "Omitted Stratagem open key falls back to HD2 default LCtrl Hold");
    }

    // Delta omission: file without Stratagem overrides keeps HD2 factory default WASD + LCtrl Hold.
    {
        const std::string only_avatar = R"(
Avatar = {
    Dodge = [
        { trigger = "Press" device_type = "Keyboard" input = "left alt" input_type = "Button" fixed_layout_id = 56 }
    ]
}
Stratagem = {
    Up = [
        { trigger = "Press" device_type = "PadXBOX" input = "XboxUp" input_type = "Button" }
    ]
}
)";
        const auto in = hd2::ParseHd2InputSettingsContent(only_avatar);
        CHECK(in.file_found && !in.AnyDirectionsFromFile(),
              "Pad-only Stratagem.Up does not overwrite default keyboard direction");
        CHECK(in.EffectiveDirectionPreset() == hd2::DirectionKeyPreset::Wasd &&
                  in.dir_up_vk == 'W' && in.dir_down_vk == 'S' &&
                  in.dir_left_vk == 'A' && in.dir_right_vk == 'D',
              "Delta config with no keyboard overrides resolves to HD2 default WASD");
    }

    // Custom open key (multi-bind Keyboard + Mouse side button + Gamepad), Toggle trigger, Numpad directions, and fixed_layout_id fallback.
    {
        const std::string custom_cfg = R"(
Stratagem = {
    Start = [
        { trigger = "Press" device_type = "PadXBOX" input = "XboxRightShoulder" input_type = "Button" }
        { trigger = "Tap" device_type = "Keyboard" input = "caps lock" input_type = "Button" }
        { trigger = "Hold" device_type = "Mouse" input = "MouseButton4" input_type = "Button" }
        { trigger = "Hold" device_type = "Mouse" input = "MouseButtonLeft" input_type = "Button" }
        { trigger = "Y+" device_type = "Mouse" input = "MouseWheel" input_type = "Axis" }
    ]
    Up = [ { trigger = "Press" device_type = "Keyboard" input = "numpad 8" input_type = "Button" fixed_layout_id = 72 } ]
    Down = [ { trigger = "Press" device_type = "Keyboard" input = "numpad 2" input_type = "Button" fixed_layout_id = 80 } ]
    Left = [ { trigger = "Press" device_type = "Keyboard" input = "numpad 4" input_type = "Button" fixed_layout_id = 75 } ]
    Right = [ { trigger = "Press" device_type = "Keyboard" input = "numpad 6" input_type = "Button" fixed_layout_id = 77 } ]
}
)";
        const auto in = hd2::ParseHd2InputSettingsContent(custom_cfg);
        CHECK(in.open_key_from_file && in.open_key_vk == VK_CAPITAL &&
                  in.open_key_behavior == hd2::OpenKeyBehavior::Toggle,
              "Parsed CapsLock Toggle as primary open key");
        CHECK(in.open_bindings.size() == 2 &&
                  in.open_bindings[0].vk == VK_CAPITAL &&
                  in.open_bindings[1].vk == VK_XBUTTON1,
              "Retains multi-bound MouseButton4 candidate while ignoring MouseButtonLeft and Axis");
        CHECK(in.gamepad_open_from_file && in.gamepad_open_button == hd2::GamepadButton::RB &&
                  in.gamepad_open_behavior == hd2::OpenKeyBehavior::Toggle,
              "Parsed PadXBOX RB Toggle open binding");
        CHECK(in.EffectiveDirectionPreset() == hd2::DirectionKeyPreset::Custom &&
                  in.dir_up_vk == VK_NUMPAD8 && in.dir_down_vk == VK_NUMPAD2 &&
                  in.dir_left_vk == VK_NUMPAD4 && in.dir_right_vk == VK_NUMPAD6,
              "Parsed Numpad 8/2/4/6 as Custom direction preset (distinguished from Arrow fixed_layout_id)");

        // Multi-bind mismatch check: MouseButton4 + Hold matches one of the multi-bound candidates!
        hd2::Hd2UserSettings full{};
        full.found = true;
        full.hdr_enabled = true;
        full.input = in;
        hd2::AppConfig app_cfg = hd2::DefaultConfig();
        app_cfg.open_key_vk = VK_XBUTTON1;
        app_cfg.open_key_behavior = hd2::OpenKeyBehavior::Hold;
        app_cfg.direction_preset = hd2::DirectionKeyPreset::Arrows;
        app_cfg.capture_backend = hd2::CaptureBackend::GdiSafe;
        const auto mm = hd2::ComputeHd2ConfigMismatch(app_cfg, full);
        CHECK(!mm.open_key_mismatch && !mm.open_behavior_mismatch,
              "Multi-bound MouseButton4 Hold produces no false open-key mismatch");
        CHECK(mm.directions_mismatch && mm.hdr_mismatch,
              "Detects direction mismatch (Arrows vs Numpad) and HDR mismatch (GdiSafe vs hdr_enabled)");
        auto crossed = app_cfg;
        crossed.open_key_behavior = hd2::OpenKeyBehavior::Toggle;
        const auto mouse_toggle = hd2::ComputeHd2ConfigMismatch(crossed, full);
        CHECK(!mouse_toggle.open_key_mismatch && mouse_toggle.open_behavior_mismatch,
              "MouseButton4 Toggle cannot borrow the CapsLock trigger");
        crossed.open_key_vk = VK_CAPITAL;
        CHECK(!hd2::ComputeHd2ConfigMismatch(crossed, full).open_behavior_mismatch,
              "CapsLock Toggle matches its own binding");
        crossed.open_key_behavior = hd2::OpenKeyBehavior::Hold;
        const auto caps_hold = hd2::ComputeHd2ConfigMismatch(crossed, full);
        CHECK(!caps_hold.open_key_mismatch && caps_hold.open_behavior_mismatch,
              "CapsLock Hold cannot borrow the MouseButton4 trigger");

        CHECK(hd2::ApplyHd2SettingsToConfig(app_cfg, full, true, true, true),
              "ApplyHd2SettingsToConfig updates mismatched fields");
        CHECK(app_cfg.capture_backend == hd2::CaptureBackend::Auto,
              "ApplyHd2SettingsToConfig switches HDR backend to Auto");
        CHECK(!hd2::ComputeHd2ConfigMismatch(app_cfg, full).Any(),
              "No mismatches remain after ApplyHd2SettingsToConfig");
    }

    // Avatar.OpenStratagemList fallback + localized fixed_layout_id scan-code fallback.
    {
        const std::string avatar_open = R"(
Avatar = {
    OpenStratagemList = [
        { trigger = "Hold" device_type = "Keyboard" input = "localized_ctrl_name" input_type = "Button" fixed_layout_id = 29 }
    ]
}
)";
        const auto in = hd2::ParseHd2InputSettingsContent(avatar_open);
        CHECK(in.open_key_from_file && in.open_key_vk == VK_LCONTROL,
              "Avatar.OpenStratagemList + fixed_layout_id=29 fallback resolves to VK_LCONTROL");
    }

    // Steam loginusers.vdf parsing & multi-account / AppData arbitration.
    {
        const std::string vdf = R"(
"users"
{
    "76561198000001000"
    {
        "AccountName"   "older"
        "MostRecent"    "0"
        "Timestamp"     "1700000000"
    }
    "76561198000002000"
    {
        "AccountName"   "active"
        "MostRecent"    "1"
        "Timestamp"     "1735000000"
    }
}
)";
        const uint32_t expected_acct = static_cast<uint32_t>(76561198000002000ULL - 76561197960265728ULL);
        CHECK(hd2::ParseSteamMostRecentAccountId(vdf) == expected_acct,
              "ParseSteamMostRecentAccountId extracts MostRecent Steam3 AccountID");

        const auto arb_hd2 = tmp_root / L"arb_hd2";
        const auto arb_steam = tmp_root / L"arb_steam";
        const auto acct1_remote = arb_steam / L"userdata" / std::to_wstring(expected_acct - 1000u) / L"553850" / L"remote";
        const auto acct2_remote = arb_steam / L"userdata" / std::to_wstring(expected_acct) / L"553850" / L"remote";
        std::filesystem::create_directories(arb_hd2 / L"saves", ec);
        std::filesystem::create_directories(arb_steam / L"config", ec);
        std::filesystem::create_directories(acct1_remote, ec);
        std::filesystem::create_directories(acct2_remote, ec);

        std::ofstream(arb_hd2 / L"user_settings.config", std::ios::binary)
            << "borderless_fullscreen = true\nhdr_enabled = false\n";
        std::ofstream(arb_steam / L"config" / L"loginusers.vdf", std::ios::binary) << vdf;

        const auto f_acct1 = acct1_remote / L"input_settings.config";
        const auto f_acct2 = acct2_remote / L"input_settings.config";
        std::ofstream(f_acct1, std::ios::binary)
            << "Stratagem = { Up = [{ device_type = \"Keyboard\" input = \"i\" input_type = \"Button\" }] }\n";
        std::ofstream(f_acct2, std::ios::binary)
            << "Stratagem = { Up = [{ device_type = \"Keyboard\" input = \"up\" input_type = \"Button\" }] "
               "Down = [{ device_type = \"Keyboard\" input = \"down\" input_type = \"Button\" }] "
               "Left = [{ device_type = \"Keyboard\" input = \"left\" input_type = \"Button\" }] "
               "Right = [{ device_type = \"Keyboard\" input = \"right\" input_type = \"Button\" }] }\n";
        const auto now_ft = std::filesystem::file_time_type::clock::now();
        std::filesystem::last_write_time(f_acct1, now_ft, ec);
        std::filesystem::last_write_time(f_acct2, now_ft - std::chrono::seconds(1), ec);

        const auto res1 = hd2::ReadHd2UserSettingsFromDirs(arb_hd2, {arb_steam});
        CHECK(res1.found && res1.input.file_found &&
                  res1.input.EffectiveDirectionPreset() == hd2::DirectionKeyPreset::Arrows,
              "Within 2s mtime tie window, MostRecent Steam account input_settings.config wins");

        // Now place a 60s newer local AppData save with IJKL -> newer mtime wins cleanly.
        const auto f_local = arb_hd2 / L"saves" / L"local_input_settings.config";
        std::ofstream(f_local, std::ios::binary)
            << "Stratagem = { Up = [{ device_type = \"Keyboard\" input = \"i\" input_type = \"Button\" }] "
               "Down = [{ device_type = \"Keyboard\" input = \"k\" input_type = \"Button\" }] "
               "Left = [{ device_type = \"Keyboard\" input = \"j\" input_type = \"Button\" }] "
               "Right = [{ device_type = \"Keyboard\" input = \"l\" input_type = \"Button\" }] }\n";
        std::filesystem::last_write_time(f_local, now_ft + std::chrono::seconds(60), ec);
        const auto res2 = hd2::ReadHd2UserSettingsFromDirs(arb_hd2, {arb_steam});
        CHECK(res2.input.file_found && res2.input.dir_up_vk == 'I' && res2.input.dir_left_vk == 'J',
              "Significantly newer local saves\\*_input_settings.config overrides older Steam Cloud file");
    }

    // Verify Auto capture backend resolution against HD2 hdr_enabled.
    {
        hd2::Hd2UserSettings hdr_on{};
        hdr_on.found = true;
        hdr_on.hdr_enabled = true;
        hd2::Hd2UserSettings hdr_off{};
        hdr_off.found = true;
        hdr_off.hdr_enabled = false;
        hd2::Hd2UserSettings missing{};
        CHECK(hd2::ResolveEffectiveCaptureBackend(hd2::CaptureBackend::Auto, hdr_on) == hd2::CaptureBackend::WgcHdr,
              "Auto capture backend resolves to WgcHdr when HD2 hdr_enabled=true");
        CHECK(hd2::ResolveEffectiveCaptureBackend(hd2::CaptureBackend::Auto, hdr_off) == hd2::CaptureBackend::GdiSafe,
              "Auto capture backend resolves to GdiSafe when HD2 hdr_enabled=false");
        CHECK(hd2::ResolveEffectiveCaptureBackend(hd2::CaptureBackend::Auto, missing) == hd2::CaptureBackend::GdiSafe,
              "Auto capture backend resolves to GdiSafe when HD2 config is absent");
        CHECK(hd2::ResolveEffectiveCaptureBackend(hd2::CaptureBackend::GdiSafe, hdr_on) == hd2::CaptureBackend::GdiSafe,
              "Explicit GdiSafe stays GdiSafe even when HD2 hdr_enabled=true");
        CHECK(hd2::ResolveEffectiveCaptureBackend(hd2::CaptureBackend::WgcHdr, hdr_off) == hd2::CaptureBackend::WgcHdr,
              "Explicit WgcHdr stays WgcHdr even when HD2 hdr_enabled=false");
    }

    std::filesystem::remove_all(tmp_root, ec);
}

void TestHudRegressionSamples(const std::filesystem::path& repo_root, const hd2::StratagemDatabase& db) {
    std::cout << "--- TestHudRegressionSamples ---\n";
    const auto dir = repo_root / L"probe" / L"regression_samples";
    if (!std::filesystem::exists(dir)) {
        std::cout << "[SKIP] regression_samples not found\n";
        return;
    }

    hd2::FastScreenCapturer loader;
    std::vector<std::filesystem::path> jsons;
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
        if (e.is_regular_file() && e.path().extension() == L".json") {
            jsons.push_back(e.path());
        }
    }
    std::sort(jsons.begin(), jsons.end());
    CHECK(!jsons.empty(), "Found regression sample JSONs");

    int total_samples = 0;
    int hdr_sky_samples = 0;
    int hdr_sky_perfect_6of6 = 0;
    int total_unknown_noise = 0;
    double sum_ms = 0.0;

    const std::vector<std::string> kExpectedHdrSky6 = {
        "sos_beacon",
        "resupply",
        "m_105_stalwart",
        "b_1_supply_pack",
        "md_8_gas_mines",
        "exo_49_emancipator_exosuit",
    };

    for (const auto& jp : jsons) {
        std::ifstream ifs(jp, std::ios::binary);
        if (!ifs) continue;
        nlohmann::json meta = nlohmann::json::parse(ifs);
        const std::string png_name = meta.value("png_file", "");
        const int full_w = meta.value("full_width", 3840);
        const int full_h = meta.value("full_height", 2160);
        const auto& old_items = meta["items"];

        hd2::BgraImage img;
        std::string err;
        const auto png_path = dir / hd2::Utf8ToWide(png_name);
        if (!loader.LoadPng(png_path, img, err)) {
            CHECK(false, "Failed to load regression PNG: " + png_name + " (" + err + ")");
            continue;
        }

        // Fresh recognizer per sample so tests are order-independent
        hd2::HudStratagemRecognizer rec;
        const auto res = rec.Recognize(img, full_w, full_h, db);
        ++total_samples;
        sum_ms += res.elapsed_ms;

        std::vector<std::string> got_ids;
        for (const auto& gi : res.items) {
            got_ids.push_back(gi.stratagem_id);
            if (gi.unknown_new) ++total_unknown_noise;
        }

        if (png_name.find("hud_20261214_173459_719") != std::string::npos ||
            png_name.find("hud_20261214_173500_078") != std::string::npos) {
            // Closed-HUD pure-white HDR sky frames: must return 0 items (zero false positives).
            CHECK(got_ids.empty(), png_name + " closed HUD returns 0 items");
        } else if (png_name.find("hud_20261214_1734") != std::string::npos) {
            ++hdr_sky_samples;
            if (got_ids == kExpectedHdrSky6) {
                ++hdr_sky_perfect_6of6;
            } else {
                std::cout << "  [HDR-SKY] " << png_name << ": got " << got_ids.size() << " [";
                for (size_t i = 0; i < got_ids.size(); ++i) {
                    if (i) std::cout << ", ";
                    std::cout << got_ids[i];
                }
                std::cout << "] (" << res.elapsed_ms << "ms)\n";
            }
        } else {
            // Normal daylight/combat captures (20261213_*): every old DB-verified item must still be recalled.
            for (const auto& oi : old_items) {
                if (!oi.value("db_verified", false)) continue;
                const std::string exp_id = oi.value("id", "");
                const bool found = std::find(got_ids.begin(), got_ids.end(), exp_id) != got_ids.end();
                CHECK(found, png_name + " recalls DB-verified " + exp_id);
            }
            CHECK(!res.disruptor_detected, png_name + " does not falsely trigger Disruptor");
        }
    }

    const double avg_ms = total_samples > 0 ? (sum_ms / total_samples) : 0.0;
    std::cout << "  Samples: " << total_samples
              << " | Pure-white HDR sky 6/6 exact: " << hdr_sky_perfect_6of6 << "/" << hdr_sky_samples
              << " | Unknown/noise items: " << total_unknown_noise
              << " | Avg recognize: " << avg_ms << " ms\n";

    CHECK(hdr_sky_samples == 16 && hdr_sky_perfect_6of6 == 16,
          "Pure-white HDR sky series achieves 16/16 (100%) exact 6-stratagem recall");
    CHECK(total_unknown_noise == 0,
          "Zero truncated/unknown noise artifacts across all 20 regression samples");
}

void TestSvgRasterizer() {
    std::cout << "--- TestSvgRasterizer ---\n";
    hd2::BgraImage out;
    const std::string non_square_svg =
        "<svg viewBox=\"0 0 120 60\" xmlns=\"http://www.w3.org/2000/svg\">"
        "<rect x=\"0\" y=\"0\" width=\"120\" height=\"60\" fill=\"#facc15\"/></svg>";
    CHECK(hd2::WikiIconFetcher::RasterizeSvgToBgra(non_square_svg, 96, out) &&
          out.width == 96 && out.height == 96,
          "Non-square SVG rasterizes cleanly to 96x96");
    // Top row (y=2) should be charcoal letterbox, middle row (y=48) should be yellow!
    const uint8_t top_r = out.bgra[(2 * 96 + 48) * 4 + 2];
    const uint8_t mid_r = out.bgra[(48 * 96 + 48) * 4 + 2];
    CHECK(top_r < 30 && mid_r > 200, "Non-square SVG preserves aspect ratio via centered letterboxing");
}

void TestGamepadAndWheelMath() {
    std::cout << "--- TestGamepadAndWheelMath ---\n";
    float nx = 1.0f, ny = 1.0f;
    // Inside deadzone -> (0, 0)
    hd2::GamepadEngine::NormalizeStick(5000, -4000, 0.28f, nx, ny);
    CHECK(nx == 0.0f && ny == 0.0f, "Stick inside deadzone normalizes to (0, 0)");

    // Full UP (+32767 in XInput Y) -> screen UP (ny = -1.0)
    hd2::GamepadEngine::NormalizeStick(0, 32767, 0.28f, nx, ny);
    CHECK(std::fabs(nx) < 0.01f && ny < -0.98f, "Stick full UP maps to screen -Y");

    // Full RIGHT (+32767 in X) -> screen +X
    hd2::GamepadEngine::NormalizeStick(32767, 0, 0.28f, nx, ny);
    CHECK(nx > 0.98f && std::fabs(ny) < 0.01f, "Stick full RIGHT maps to screen +X");

    // Diagonal clamped magnitude <= 1.0
    hd2::GamepadEngine::NormalizeStick(32767, 32767, 0.28f, nx, ny);
    CHECK(std::hypot(nx, ny) <= 1.001f && nx > 0.65f && ny < -0.65f, "Diagonal stick normalized & clamped");

    // Button & trigger checks
    CHECK(hd2::GamepadEngine::IsButtonPressed(0x0100, 0, 0, hd2::GamepadButton::LB), "LB bitmask detected");
    CHECK(!hd2::GamepadEngine::IsButtonPressed(0x0100, 0, 0, hd2::GamepadButton::RB), "RB bitmask false when LB");
    CHECK(hd2::GamepadEngine::IsButtonPressed(0, 150, 0, hd2::GamepadButton::LT), "LT analog threshold detected");
    CHECK(!hd2::GamepadEngine::IsButtonPressed(0, 50, 0, hd2::GamepadButton::LT), "LT below threshold false");
    CHECK(hd2::GamepadEngine::IsButtonPressed(0, 0, 200, hd2::GamepadButton::RT), "RT analog threshold detected");

    // RadialWheelTracker::SetVector maps 4-sector cardinal directions cleanly
    hd2::RadialWheelTracker tracker;
    tracker.Configure(4, 30.0f, 128.0f);
    CHECK(tracker.SetVector(0.0f, -100.0f).sector == 0, "SetVector UP -> sector 0");
    CHECK(tracker.SetVector(100.0f, 0.0f).sector == 1, "SetVector RIGHT -> sector 1");
    CHECK(tracker.SetVector(0.0f, 100.0f).sector == 2, "SetVector DOWN -> sector 2");
    CHECK(tracker.SetVector(-100.0f, 0.0f).sector == 3, "SetVector LEFT -> sector 3");
    CHECK(tracker.SetVector(0.0f, 0.0f).sector == -1, "SetVector center -> deadzone -1");

    hd2::GamepadFlickRelease flick;
    flick.OnCenter(tracker.Evaluate().sector, 50);
    CHECK(flick.ReleaseSector(60) == -1, "Centered stick without a selection cannot commit");
    tracker.Configure(0, 30.0f, 128.0f);
    tracker.SetVector(0.0f, 100.0f);
    tracker.Configure(4, 30.0f, 128.0f);
    flick.OnCenter(tracker.Evaluate().sector, 320);
    tracker.SetVector(0.0f, 0.0f);
    CHECK(flick.ReleaseSector(340) == 2, "Steady aim during HUD load followed by 20ms neutral retains the visible sector");
    flick.OnCenter(tracker.Evaluate().sector, 490);
    CHECK(flick.ReleaseSector(500) == 2 && flick.ReleaseSector(501) == -1,
          "Repeated neutral packets do not extend the inclusive 180ms release window");
    flick.OnCenter(0, 600);
    CHECK(flick.ReleaseSector(615) == 0, "Re-aiming starts a new release window for the latest sector");
    flick = {};
    CHECK(flick.ReleaseSector(620) == -1, "Closing or replacing the layout drops the old sector");

    // GamepadConfig JSON round-trip & clamping
    hd2::AppConfig cfg = hd2::DefaultConfig();
    cfg.gamepad.enabled = true;
    cfg.gamepad.open_button = hd2::GamepadButton::RB;
    cfg.gamepad.open_behavior = hd2::OpenKeyBehavior::Toggle;
    cfg.gamepad.select_stick = hd2::GamepadStick::LeftStick;
    cfg.gamepad.confirm_button = hd2::GamepadButton::A;
    cfg.gamepad.repeat_last_button = hd2::GamepadButton::Y;
    cfg.gamepad.stick_deadzone = 0.35f;
    cfg.gamepad.aim_crosshair_on_lt = false;
    const auto j = hd2::ConfigToJson(cfg);
    hd2::AppConfig restored = hd2::DefaultConfig();
    hd2::ConfigFromJson(j, restored);
    CHECK(restored.gamepad == cfg.gamepad, "GamepadConfig JSON round-trips identically");
    CHECK(!restored.gamepad.ConfirmWithOpenButton(), "A distinct confirmation key stays independent");
    hd2::ConfigFromJson({{"gamepad", {{"open_button", 1}, {"confirm_button", 1}, {"open_behavior", "hold"}}}}, restored);
    CHECK(restored.gamepad.confirm_button == hd2::GamepadButton::None && restored.gamepad.ConfirmWithOpenButton(),
          "Holding and confirming with LB normalizes to release-to-confirm");
    hd2::Hd2UserSettings settings{};
    settings.input.gamepad_open_from_file = true;
    settings.input.gamepad_open_button = hd2::GamepadButton::A;
    hd2::ApplyHd2SettingsToConfig(cfg, settings, false, false, true);
    CHECK(cfg.gamepad.open_button == hd2::GamepadButton::A && cfg.gamepad.confirm_button == hd2::GamepadButton::None,
          "Syncing the gamepad opener also resolves a newly overlapping confirmation key");
}

void TestLoadoutAutoEquipLocator(const hd2::StratagemDatabase& db) {
    std::cout << "--- TestLoadoutAutoEquipLocator ---\n";

    {
        using Equip = hd2::LoadoutAutoEquipper;
        const hd2::RectI strip{12, 4, 16, 8, 32, 16};
        const hd2::BgraImage before{32, 16, std::vector<uint8_t>(32 * 16 * 4, 0)};
        hd2::BgraImage after = before;
        hd2::BgraImage probe{16, 8, std::vector<uint8_t>(16 * 8 * 4, 15)};
        for (int y = 4; y < 12; ++y) {
            auto first = after.bgra.begin() + (y * 32 + 12) * 4;
            std::fill_n(first, 16 * 4, static_cast<uint8_t>(15));
        }
        CHECK(Equip::PanelHasSettled(before, probe, after, strip, true), "Stable changed top slots can proceed early");
        CHECK(Equip::PanelHasSettled(before, probe, after, strip, false), "Stable changed scroll ROI can proceed early");
        CHECK(!Equip::PanelHasSettled(after, probe, after, strip, true), "An unchanged slot still waits for verification");
        CHECK(!Equip::PanelHasSettled(before, {}, after, strip, false), "A missing ROI sample uses normal wait");
        CHECK(!Equip::PanelHasSettled(before, probe, after, {20, 4, 16, 8}, true), "Out of bounds ROI is rejected");
        std::fill(probe.bgra.begin(), probe.bgra.end(), uint8_t{60});
        CHECK(!Equip::PanelHasSettled(before, probe, after, strip, false), "A moving list cannot finish early");
        std::fill(after.bgra.begin(), after.bgra.end(), uint8_t{60});
        CHECK(!Equip::PanelHasSettled(before, probe, after, strip, true), "Picker closing still waits the full delay");
    }

    // Build 4 visually distinct synthetic 96x96 icons (2 red, 1 blue, 1 green) via software SVG rasterizer.
    const std::pair<std::string, std::string> samples[4] = {
        {"eagle_500kg_bomb",
         "<svg viewBox=\"0 0 64 64\" xmlns=\"http://www.w3.org/2000/svg\">"
         "<rect x=\"2\" y=\"2\" width=\"60\" height=\"60\" fill=\"#2a0f0d\" stroke=\"#f25747\" stroke-width=\"4\"/>"
         "<polygon points=\"32,10 52,50 12,50\" fill=\"#ffffff\"/></svg>"},
        {"eagle_airstrike",
         "<svg viewBox=\"0 0 64 64\" xmlns=\"http://www.w3.org/2000/svg\">"
         "<rect x=\"2\" y=\"2\" width=\"60\" height=\"60\" fill=\"#2a0f0d\" stroke=\"#f25747\" stroke-width=\"4\"/>"
         "<rect x=\"12\" y=\"14\" width=\"40\" height=\"10\" fill=\"#ffffff\"/>"
         "<rect x=\"12\" y=\"38\" width=\"40\" height=\"10\" fill=\"#facc15\"/></svg>"},
        {"ac_8_autocannon",
         "<svg viewBox=\"0 0 64 64\" xmlns=\"http://www.w3.org/2000/svg\">"
         "<rect x=\"2\" y=\"2\" width=\"60\" height=\"60\" fill=\"#0d1e2b\" stroke=\"#4db8f5\" stroke-width=\"4\"/>"
         "<circle cx=\"32\" cy=\"32\" r=\"18\" fill=\"#ffffff\"/></svg>"},
        {"a_g_16_gatling_sentry",
         "<svg viewBox=\"0 0 64 64\" xmlns=\"http://www.w3.org/2000/svg\">"
         "<rect x=\"2\" y=\"2\" width=\"60\" height=\"60\" fill=\"#0e2416\" stroke=\"#52d975\" stroke-width=\"4\"/>"
         "<rect x=\"26\" y=\"10\" width=\"12\" height=\"44\" fill=\"#ffffff\"/>"
         "<rect x=\"10\" y=\"26\" width=\"44\" height=\"12\" fill=\"#ffffff\"/></svg>"},
    };

    hd2::LoadoutRecognizer rec;
    std::array<hd2::BgraImage, 4> icons;
    for (int i = 0; i < 4; ++i) {
        CHECK(hd2::WikiIconFetcher::RasterizeSvgToBgra(samples[i].second, 96, icons[i]),
              "Rasterize synthetic icon " + samples[i].first);
        rec.RegisterWikiIcon(samples[i].first, icons[i]);
    }

    // Compose a 1920x1080 synthetic Hellpod screen:
    // - Picker grid at (180 + col*82, 220 + row*82), icon size 64x64
    // - Bottom 4-slot bar at y=860 containing a duplicate copy of eagle_500kg_bomb (must be excluded!)
    hd2::BgraImage frame;
    frame.width = 1920;
    frame.height = 1080;
    frame.bgra.assign(static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height) * 4u, 22);
    for (size_t i = 3; i < frame.bgra.size(); i += 4) frame.bgra[i] = 255;

    auto blit_scaled = [&](const hd2::BgraImage& src, int dst_x, int dst_y, int dst_sz) {
        hd2::BgraImage scaled = hd2::HudStratagemRecognizer::CropAndResizeIcon(src, 0, 0, src.width, src.height, dst_sz);
        for (int y = 0; y < dst_sz; ++y) {
            const uint8_t* srow = scaled.bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(dst_sz) * 4u;
            uint8_t* drow = frame.bgra.data() + (static_cast<size_t>(dst_y + y) * static_cast<size_t>(frame.width) + static_cast<size_t>(dst_x)) * 4u;
            std::memcpy(drow, srow, static_cast<size_t>(dst_sz) * 4u);
        }
    };

    const int gx[4] = {180, 262, 180, 262};
    const int gy[4] = {220, 220, 302, 302};
    for (int i = 0; i < 4; ++i) {
        blit_scaled(icons[i], gx[i], gy[i], 64);
    }
    // Place duplicate eagle_500kg_bomb inside the bottom loadout bar
    blit_scaled(icons[0], 200, 860, 72);

    const hd2::RectI search_roi{0, 60, 1500, 920};
    const hd2::RectI bar_exclude{160, 830, 500, 140};

    int hint_sz = 0;
    for (int i = 0; i < 4; ++i) {
        const auto loc = hd2::LoadoutAutoEquipper::LocateIconInFrame(
            frame, samples[i].first, rec, db, search_roi, bar_exclude, hint_sz, 0.60f);
        CHECK(loc.found && loc.confirmed_top1, "LocateIconInFrame finds & #1-confirms " + samples[i].first);
        if (loc.found) {
            const int cx = loc.x + loc.size / 2;
            const int cy = loc.y + loc.size / 2;
            const int exp_cx = gx[i] + 32;
            const int exp_cy = gy[i] + 32;
            CHECK(std::abs(cx - exp_cx) <= 3 && std::abs(cy - exp_cy) <= 3,
                  "Located center within 3px of picker icon (and excluded bottom bar!) for " + samples[i].first);
            if (hint_sz == 0) hint_sz = loc.size;
        }
    }

    // Single-pass multi-target locator (LocateAnyTargetInFrame) across all 4 targets:
    // Pass targets in reverse Green -> Blue -> Red order and verify strict Red -> Blue -> Green selection!
    {
        std::vector<std::string> remaining = {
            samples[3].first, samples[2].first, samples[1].first, samples[0].first};
        std::vector<hd2::StratagemColor> picked_colors;
        int found_multi = 0;
        int multi_hint = 0;
        while (!remaining.empty()) {
            hd2::IconMatchLocation mloc{};
            const int hit_idx = hd2::LoadoutAutoEquipper::LocateAnyTargetInFrame(
                frame, remaining, rec, db, search_roi, bar_exclude, multi_hint, mloc, 0.58f);
            if (hit_idx < 0 || hit_idx >= static_cast<int>(remaining.size())) break;
            const std::string picked_id = remaining[static_cast<size_t>(hit_idx)];
            CHECK(mloc.found && mloc.confirmed_top1,
                  "LocateAnyTargetInFrame #1-confirms " + picked_id);
            if (const auto* e = db.FindById(picked_id)) {
                picked_colors.push_back(e->color);
            }
            if (multi_hint == 0 && mloc.size > 0) multi_hint = mloc.size;
            remaining.erase(remaining.begin() + hit_idx);
            ++found_multi;
        }
        CHECK(found_multi == 4, "LocateAnyTargetInFrame locates all 4 targets in single-pass grid");
        CHECK(picked_colors.size() == 4 &&
                  picked_colors[0] == hd2::StratagemColor::Red &&
                  picked_colors[1] == hd2::StratagemColor::Red &&
                  picked_colors[2] == hd2::StratagemColor::Blue &&
                  picked_colors[3] == hd2::StratagemColor::Green,
              "LocateAnyTargetInFrame strictly prioritizes Red -> Blue -> Green on multi-match frames");
    }

    // Poisoned HUD icon_cache cross-validation & GetIconImages index contract tests:
    // 1) Verify GetIconImages returns [0]=in-game, [1]=wiki (matching GetIconFeatures & EdgeBankCache!).
    // 2) Verify PurgeMismatchedInGameIcons cross-Wiki dominance check catches same-color mislabeled cache
    //    entries even when self_sim clears a loose floor (min_sim = 0.0f).
    // 3) Verify EdgeBankCache + RegisterInGameIcon keep LocateAnyTargetInFrame locked on the true Wiki icon.
    {
        hd2::LoadoutRecognizer order_rec;
        const hd2::BgraImage hud_copy =
            hd2::HudStratagemRecognizer::CropAndResizeIcon(icons[0], 0, 0, icons[0].width, icons[0].height, 64);
        order_rec.RegisterWikiIcon(samples[0].first, icons[0]);
        CHECK(order_rec.RegisterInGameIcon(samples[0].first, hud_copy, 0.90f),
              "RegisterInGameIcon accepts consistent HUD copy");
        std::array<const hd2::BgraImage*, 2> imgs{};
        const int n_imgs = order_rec.GetIconImages(samples[0].first, imgs);
        CHECK(n_imgs == 2 && imgs[0] && imgs[1] && imgs[0]->width == 64 && imgs[1]->width == 96,
              "GetIconImages preserves [0]=in-game, [1]=wiki order matching GetIconFeatures & EdgeBankCache");

        // Cross-Wiki purge test: load mismatched icons[0] under samples[1] BEFORE Wiki is loaded, then purge
        // with min_sim=0.0f so ONLY the cross-Wiki dominance rule (+0.10 margin) can trigger the purge.
        hd2::LoadoutRecognizer cross_rec;
        CHECK(cross_rec.RegisterInGameIcon(samples[1].first, icons[0], 0.90f),
              "Pre-Wiki RegisterInGameIcon accepts legacy unvalidated cache entry");
        cross_rec.RegisterWikiIcon(samples[0].first, icons[0]);
        cross_rec.RegisterWikiIcon(samples[1].first, icons[1]);
        const int purged_cross = cross_rec.PurgeMismatchedInGameIcons({}, 0.0f);
        CHECK(purged_cross == 1 && cross_rec.InGameIconCount() == 0,
              "PurgeMismatchedInGameIcons purges same-color cross-Wiki poisoned cache entry");

        hd2::LoadoutRecognizer poisoned_rec;
        for (int i = 0; i < 4; ++i) {
            poisoned_rec.RegisterWikiIcon(samples[i].first, icons[i]);
        }
        CHECK(!poisoned_rec.RegisterInGameIcon(samples[1].first, icons[0], 0.90f),
              "RegisterInGameIcon refuses poisoned eagle_500kg_bomb under eagle_airstrike");
        hd2::IconMatchLocation ploc{};
        const int phit = hd2::LoadoutAutoEquipper::LocateAnyTargetInFrame(
            frame, {samples[1].first}, poisoned_rec, db, search_roi, bar_exclude, 64, ploc, 0.58f);
        CHECK(phit == 0 && ploc.found, "Locator rejects poisoned HUD icon_cache and finds true target via Wiki icon");
        if (ploc.found) {
            const int pcx = ploc.x + ploc.size / 2;
            const int pcy = ploc.y + ploc.size / 2;
            CHECK(std::abs(pcx - (gx[1] + 32)) <= 4 && std::abs(pcy - (gy[1] + 32)) <= 4,
                  "Locator clicks real eagle_airstrike instead of poisoned eagle_500kg_bomb");
        }
    }

    // Category-aware scroll planner & overshoot early-stop (fixed HD2 order: Red=0 -> Blue=1 -> Green=2)
    {
        hd2::HellpodPickerLayout pure_red{};
        pure_red.open = true;
        pure_red.dominant_category = 0;
        pure_red.red_frac = 0.044f;
        pure_red.blue_frac = 0.000f;
        pure_red.green_frac = 0.001f;

        hd2::HellpodPickerLayout red_blue_edge{};
        red_blue_edge.open = true;
        red_blue_edge.dominant_category = 0;
        red_blue_edge.red_frac = 0.030f;
        red_blue_edge.blue_frac = 0.0086f;
        red_blue_edge.green_frac = 0.0036f;

        hd2::HellpodPickerLayout one_red_four_blue{};
        one_red_four_blue.open = true;
        one_red_four_blue.dominant_category = 1;
        one_red_four_blue.red_frac = 0.0084f;
        one_red_four_blue.blue_frac = 0.0202f;
        one_red_four_blue.green_frac = 0.0012f;

        hd2::HellpodPickerLayout one_green_four_blue{};
        one_green_four_blue.open = true;
        one_green_four_blue.dominant_category = 1;
        one_green_four_blue.red_frac = 0.0005f;
        one_green_four_blue.blue_frac = 0.0200f;
        one_green_four_blue.green_frac = 0.0085f;

        hd2::HellpodPickerLayout pure_blue{};
        pure_blue.open = true;
        pure_blue.dominant_category = 1;
        pure_blue.red_frac = 0.0005f;
        pure_blue.blue_frac = 0.025f;
        pure_blue.green_frac = 0.001f;

        hd2::HellpodPickerLayout pure_green{};
        pure_green.open = true;
        pure_green.dominant_category = 2;
        pure_green.red_frac = 0.000f;
        pure_green.blue_frac = 0.000f;
        pure_green.green_frac = 0.030f;

        CHECK(!hd2::LoadoutAutoEquipper::ChooseInitialScrollUpFirst(pure_red, 0, 2),
              "Scroll planner: from Red with Red..Green scrolls down-first");
        CHECK(hd2::LoadoutAutoEquipper::ChooseInitialScrollUpFirst(pure_blue, 0, 2),
              "Scroll planner: from Blue with Red+Green goes up to finish Red first");
        CHECK(!hd2::LoadoutAutoEquipper::ChooseInitialScrollUpFirst(pure_blue, 1, 2),
              "Scroll planner: from Blue with Blue+Green scrolls down-first");
        CHECK(hd2::LoadoutAutoEquipper::ChooseInitialScrollUpFirst(pure_green, 0, 1),
              "Scroll planner: from Green with Red/Blue scrolls up-first");
        CHECK(!hd2::LoadoutAutoEquipper::ChooseInitialScrollUpFirst(pure_green, 0, 2),
              "Scroll planner: from Green with Green still needed finishes Green at bottom first");

        CHECK(hd2::LoadoutAutoEquipper::ComputeWheelTicksForStep(pure_red, true, 1, 2, false) == 8,
              "Wheel ticks: pure Red scrolling down for Blue/Green uses 8-tick category-skip");
        CHECK(hd2::LoadoutAutoEquipper::ComputeWheelTicksForStep(red_blue_edge, true, 1, 1, false) == 7,
              "Wheel ticks: Red+Blue boundary scrolling down for Blue drops to 7-tick normal search");
        CHECK(hd2::LoadoutAutoEquipper::ComputeWheelTicksForStep(red_blue_edge, true, 2, 2, false) == 8,
              "Wheel ticks: Red+Blue boundary scrolling down for Green uses 8-tick category-skip");
        CHECK(hd2::LoadoutAutoEquipper::ComputeWheelTicksForStep(pure_blue, true, 1, 1, false) == 7,
              "Wheel ticks: inside Blue searching for Blue uses 7-tick normal search");
        CHECK(hd2::LoadoutAutoEquipper::ComputeWheelTicksForStep(pure_blue, false, 0, 0, false) == 8,
              "Wheel ticks: pure Blue scrolling up for Red uses 8-tick category-skip");
        CHECK(hd2::LoadoutAutoEquipper::ComputeWheelTicksForStep(pure_red, false, 1, 2, true) == 5,
              "Wheel ticks: reverse pass always uses fine 5-tick sweep");

        CHECK(!hd2::LoadoutAutoEquipper::ShouldEarlyStopCategoryOvershoot(one_red_four_blue, true, 0, 0),
              "Overshoot guard: does NOT stop down-sweep while 1 row of Red is still visible");
        CHECK(hd2::LoadoutAutoEquipper::ShouldEarlyStopCategoryOvershoot(pure_blue, true, 0, 0),
              "Overshoot guard: stops down-sweep for Red once inside pure Blue");
        CHECK(hd2::LoadoutAutoEquipper::ShouldEarlyStopCategoryOvershoot(pure_green, true, 0, 1),
              "Overshoot guard: stops down-sweep for Red/Blue once inside pure Green");
        CHECK(!hd2::LoadoutAutoEquipper::ShouldEarlyStopCategoryOvershoot(pure_blue, true, 2, 2),
              "Overshoot guard: never stops down-sweep while approaching Green");
        CHECK(!hd2::LoadoutAutoEquipper::ShouldEarlyStopCategoryOvershoot(one_green_four_blue, false, 2, 2),
              "Overshoot guard: does NOT stop up-sweep for Green while 1 row of Green is still visible");
        CHECK(hd2::LoadoutAutoEquipper::ShouldEarlyStopCategoryOvershoot(pure_blue, false, 2, 2),
              "Overshoot guard: stops up-sweep for Green immediately once inside pure Blue (never climbs into Red)");
        CHECK(hd2::LoadoutAutoEquipper::ShouldEarlyStopCategoryOvershoot(pure_red, false, 2, 2),
              "Overshoot guard: stops up-sweep for Green inside pure Red");
        CHECK(hd2::LoadoutAutoEquipper::ShouldEarlyStopCategoryOvershoot(pure_red, false, 1, 2),
              "Overshoot guard: stops up-sweep for Blue/Green once inside pure Red");
        CHECK(!hd2::LoadoutAutoEquipper::ShouldEarlyStopCategoryOvershoot(pure_green, false, 0, 0),
              "Overshoot guard: never stops up-sweep while approaching Red");
    }

    // Frame-diff scroll verifier (ComputeRoiMad): identical == 0, shifted grid >= 1.8, untouched region == 0
    {
        const hd2::RectI picker_roi{140, 180, 420, 320};
        const hd2::RectI empty_roi{900, 180, 400, 300};
        CHECK(hd2::LoadoutAutoEquipper::ComputeRoiMad(frame, frame, picker_roi) < 0.001f,
              "ComputeRoiMad returns ~0 for identical frames");

        hd2::BgraImage scrolled = frame;
        // Simulate scrolling the 2x2 icon grid upward by 48 pixels inside picker_roi
        for (int y = picker_roi.y; y < picker_roi.y + picker_roi.h; ++y) {
            uint8_t* dst = scrolled.bgra.data() +
                           (static_cast<size_t>(y) * static_cast<size_t>(scrolled.width) +
                            static_cast<size_t>(picker_roi.x)) * 4u;
            const int src_y = y + 48;
            if (src_y < frame.height) {
                const uint8_t* src = frame.bgra.data() +
                                     (static_cast<size_t>(src_y) * static_cast<size_t>(frame.width) +
                                      static_cast<size_t>(picker_roi.x)) * 4u;
                std::memcpy(dst, src, static_cast<size_t>(picker_roi.w) * 4u);
            }
        }
        const float mad_scrolled = hd2::LoadoutAutoEquipper::ComputeRoiMad(frame, scrolled, picker_roi);
        const float mad_untouched = hd2::LoadoutAutoEquipper::ComputeRoiMad(frame, scrolled, empty_roi);
        CHECK(mad_scrolled >= 1.8f, "ComputeRoiMad detects scrolled picker grid (>= 1.8)");
        CHECK(mad_untouched < 0.001f, "ComputeRoiMad stays ~0 outside scrolled picker ROI");
    }

    // Color chroma gate: red/blue/green synthetic icons pass their own color and reject mismatched colors
    CHECK(hd2::LoadoutAutoEquipper::PassesStratagemColorGate(frame, gx[0], gy[0], 64, hd2::StratagemColor::Red),
          "PassesStratagemColorGate accepts red icon as Red");
    CHECK(!hd2::LoadoutAutoEquipper::PassesStratagemColorGate(frame, gx[0], gy[0], 64, hd2::StratagemColor::Green),
          "PassesStratagemColorGate rejects red icon as Green");
    CHECK(hd2::LoadoutAutoEquipper::PassesStratagemColorGate(frame, gx[2], gy[2], 64, hd2::StratagemColor::Blue),
          "PassesStratagemColorGate accepts blue icon as Blue");
    CHECK(!hd2::LoadoutAutoEquipper::PassesStratagemColorGate(frame, gx[2], gy[2], 64, hd2::StratagemColor::Red),
          "PassesStratagemColorGate rejects blue icon as Red");
    CHECK(hd2::LoadoutAutoEquipper::PassesStratagemColorGate(frame, gx[3], gy[3], 64, hd2::StratagemColor::Green),
          "PassesStratagemColorGate accepts green icon as Green");
    CHECK(!hd2::LoadoutAutoEquipper::PassesStratagemColorGate(frame, 900, 180, 64, hd2::StratagemColor::Green),
          "PassesStratagemColorGate rejects neutral dark background");

    // DetectPickerLayout on synthetic 1920x1080 Player-2 open picker screen (col=1)
    {
        hd2::BgraImage p2_frame;
        p2_frame.width = 1920;
        p2_frame.height = 1080;
        p2_frame.bgra.assign(static_cast<size_t>(p2_frame.width) * static_cast<size_t>(p2_frame.height) * 4u, 18);
        for (size_t i = 3; i < p2_frame.bgra.size(); i += 4) p2_frame.bgra[i] = 255;

        auto fill_rect = [&](int rx, int ry, int rw, int rh, uint8_t r, uint8_t g, uint8_t b) {
            for (int y = ry; y < ry + rh && y < p2_frame.height; ++y) {
                if (y < 0) continue;
                uint8_t* row = p2_frame.bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(p2_frame.width) * 4u;
                for (int x = rx; x < rx + rw && x < p2_frame.width; ++x) {
                    if (x < 0) continue;
                    row[x * 4 + 0] = b;
                    row[x * 4 + 1] = g;
                    row[x * 4 + 2] = r;
                    row[x * 4 + 3] = 255;
                }
            }
        };

        // Closed screen -> open == false
        const auto closed_layout = hd2::LoadoutAutoEquipper::DetectPickerLayout(p2_frame);
        CHECK(!closed_layout.open, "DetectPickerLayout returns open=false on blank/closed screen");

        // Paint Player 2 column (x0 = 0.262 * 1920 = 503): [Z] & [C] white pills, yellow top slot, blue icon grid
        const int c1_x0 = static_cast<int>(1920 * 0.262f);
        fill_rect(c1_x0 + 60, static_cast<int>(1080 * 0.370f), 28, 28, 240, 240, 240);  // [Z]
        fill_rect(c1_x0 + 360, static_cast<int>(1080 * 0.370f), 28, 28, 240, 240, 240); // [C]
        fill_rect(c1_x0 + 14, static_cast<int>(1080 * 0.255f), 78, 4, 235, 210, 60);    // top yellow border
        fill_rect(c1_x0 + 80, static_cast<int>(1080 * 0.50f), 220, 260, 70, 195, 245);  // blue icon glyphs

        const auto open_layout = hd2::LoadoutAutoEquipper::DetectPickerLayout(p2_frame);
        CHECK(open_layout.open && open_layout.player_col == 1,
              "DetectPickerLayout detects open picker in Player 2 column");
        CHECK(open_layout.dominant_category == 1,
              "DetectPickerLayout identifies Blue/Supply dominant category");
        CHECK(open_layout.hover_pt.x > c1_x0 && open_layout.hover_pt.x < c1_x0 + 430,
              "DetectPickerLayout hover_pt lands cleanly inside Player 2 picker grid");

        // Paint a distracting multiplayer teammate in Player 3 column (bright yellow cape + wide white tooltip text
        // overlapping y=0.354..0.415) and verify DetectPickerLayout refuses to hijack onto P3!
        const int c2_x0 = static_cast<int>(1920 * 0.502f);
        fill_rect(c2_x0 + 10, static_cast<int>(1080 * 0.245f), 360, 100, 240, 215, 50);   // giant yellow teammate cape
        fill_rect(c2_x0 + 40, static_cast<int>(1080 * 0.354f), 340, 62, 16, 16, 18);      // dark tooltip background
        fill_rect(c2_x0 + 50, static_cast<int>(1080 * 0.356f), 260, 10, 240, 240, 240);   // tooltip subtitle above [Z]
        fill_rect(c2_x0 + 50, static_cast<int>(1080 * 0.382f), 320, 8, 240, 240, 240);    // thin wide Chinese title line
        fill_rect(c2_x0 + 60, static_cast<int>(1080 * 0.52f), 260, 240, 230, 80, 70);     // bright red teammate banner
        const auto mp_layout = hd2::LoadoutAutoEquipper::DetectPickerLayout(p2_frame);
        CHECK(mp_layout.open && mp_layout.player_col == 1,
              "DetectPickerLayout ignores teammate column covered by wide tooltip popup");
        const auto locked_p2 = hd2::LoadoutAutoEquipper::DetectPickerLayout(p2_frame, 1);
        CHECK(locked_p2.open && locked_p2.player_col == 1,
              "DetectPickerLayout respects locked_col=1 on valid open column");
        const auto locked_p3 = hd2::LoadoutAutoEquipper::DetectPickerLayout(p2_frame, 2);
        CHECK(!locked_p3.open,
              "DetectPickerLayout rejects tooltip-covered teammate column when locked_col=2");
    }

    // Multi-slot replacement (ABCD -> EBGF): verify exact 4-slot inspection + ChooseClosedSlotToReplace sequence
    {
        hd2::BgraImage closed_frame;
        closed_frame.width = 1920;
        closed_frame.height = 1080;
        closed_frame.bgra.assign(static_cast<size_t>(closed_frame.width) * static_cast<size_t>(closed_frame.height) * 4u, 20);
        for (size_t i = 3; i < closed_frame.bgra.size(); i += 4) closed_frame.bgra[i] = 255;

        // Place 4 stratagems [A=eagle_500kg, B=b_1_supply_pack, C=orbital_laser, D=mg_43_sentry] into P1 bottom slots
        const int slot_sz = static_cast<int>(std::lround(1080.0f * 0.0625f));
        const int slot_y = static_cast<int>(std::lround(1080.0f * 0.7795f));
        const int order[4] = {0, 2, 1, 3};  // A, B, C, D
        for (int s = 0; s < 4; ++s) {
            const int sx = static_cast<int>(std::lround(1920.0f * (0.022f + 0.0102f + static_cast<float>(s) * 0.0440f)));
            hd2::BgraImage scaled = hd2::HudStratagemRecognizer::CropAndResizeIcon(
                icons[order[s]], 0, 0, icons[order[s]].width, icons[order[s]].height, slot_sz);
            for (int y = 0; y < slot_sz; ++y) {
                const uint8_t* srow = scaled.bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(slot_sz) * 4u;
                uint8_t* drow = closed_frame.bgra.data() +
                                (static_cast<size_t>(slot_y + y) * static_cast<size_t>(closed_frame.width) +
                                 static_cast<size_t>(sx)) * 4u;
                std::memcpy(drow, srow, static_cast<size_t>(slot_sz) * 4u);
            }
        }
        // Draw bright yellow active border ring around Slot 2 (index 2 = C)
        {
            const int sx2 = static_cast<int>(std::lround(1920.0f * (0.022f + 0.0102f + 2.0f * 0.0440f)));
            for (int y = slot_y - 4; y < slot_y + slot_sz + 4; ++y) {
                uint8_t* row = closed_frame.bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(closed_frame.width) * 4u;
                for (int x = sx2 - 4; x < sx2 + slot_sz + 4; ++x) {
                    if (x >= sx2 && x < sx2 + slot_sz && y >= slot_y && y < slot_y + slot_sz) continue;
                    row[x * 4 + 0] = 40;
                    row[x * 4 + 1] = 220;
                    row[x * 4 + 2] = 245;
                    row[x * 4 + 3] = 255;
                }
            }
        }

        auto snap = hd2::LoadoutAutoEquipper::InspectPlayerLoadoutSlots(closed_frame, 0, false, rec, db);
        CHECK(snap.slot_ids[0] == samples[0].first && snap.slot_ids[1] == samples[2].first &&
              snap.slot_ids[2] == samples[1].first && snap.slot_ids[3] == samples[3].first,
              "InspectPlayerLoadoutSlots accurately identifies all 4 bottom slots [A, B, C, D]");
        CHECK(snap.active_slot_idx == 2,
              "InspectPlayerLoadoutSlots detects yellow active border ring on Slot 3 (index 2)");

        // Target is [E, B, G, F] where B == samples[2].first (already in Slot 1!)
        const std::unordered_set<std::string> desired_ebgf = {
            "orbital_120mm_he_barrage", samples[2].first, "gl_21_grenade_launcher", "eagle_strafing_run"};
        std::array<bool, 4> prot{false, false, false, false};

        // Step 1: Must pick Slot 0 (A) to replace with E
        const int pick1 = hd2::LoadoutAutoEquipper::ChooseClosedSlotToReplace(snap, desired_ebgf, prot);
        CHECK(pick1 == 0, "ABCD->EBGF step 1 replaces Slot 0 (A), keeping Slot 1 (B)");

        // Step 2: Simulate A -> E equipped in Slot 0 (both via slot_ids update & protected_slots)
        snap.slot_ids[0] = "orbital_120mm_he_barrage";
        prot[0] = true;
        const int pick2 = hd2::LoadoutAutoEquipper::ChooseClosedSlotToReplace(snap, desired_ebgf, prot);
        CHECK(pick2 == 2, "ABCD->EBGF step 2 skips Slot 0 (E) & Slot 1 (B) and replaces Slot 2 (C)");

        // Step 3: Simulate C -> G equipped in Slot 2
        snap.slot_ids[2] = "gl_21_grenade_launcher";
        prot[2] = true;
        const int pick3 = hd2::LoadoutAutoEquipper::ChooseClosedSlotToReplace(snap, desired_ebgf, prot);
        CHECK(pick3 == 3, "ABCD->EBGF step 3 skips Slots 0..2 and replaces Slot 3 (D)");

        // Step 4: Simulate D -> F equipped in Slot 3 -> must return -2 (all desired already equipped!)
        snap.slot_ids[3] = "eagle_strafing_run";
        prot[3] = true;
        const int pick4 = hd2::LoadoutAutoEquipper::ChooseClosedSlotToReplace(snap, desired_ebgf, prot);
        CHECK(pick4 == -2, "ABCD->EBGF step 4 returns -2 (all 4 desired stratagems equipped, no extra click)");

        // Also verify partially-empty [A, B, _, _] prefers empty Slot 2 before replacing filled Slot 0!
        hd2::LoadoutSlotsSnapshot partial = snap;
        partial.slot_ids = {samples[0].first, samples[2].first, "", ""};
        partial.is_empty = {false, false, true, true};
        const std::array<bool, 4> no_prot{false, false, false, false};
        const int pick_empty = hd2::LoadoutAutoEquipper::ChooseClosedSlotToReplace(partial, desired_ebgf, no_prot);
        CHECK(pick_empty == 2, "Partially-empty [A,B,_,_] prefers empty Slot 2 first to minimize reopens");
    }

    // Config round-trip & LoadoutPreset CRUD (including UTF-8 safety and min-1-preset invariant)
    hd2::AppConfig cfg = hd2::DefaultConfig();
    hd2::EnsureLoadoutPresetsInitialized(cfg);
    CHECK(!cfg.loadout_presets.empty() && hd2::GetActiveLoadoutPreset(cfg) != nullptr,
          "EnsureLoadoutPresetsInitialized guarantees at least 1 active loadout preset");

    cfg.loadout_equip_hotkey_vk = VK_F10;
    cfg.loadout_equip_step_delay_ms = 240;
    cfg.loadout_equip_debug_captures = true;

    const std::array<std::string, 4> bug_slots = {
        "eagle_500kg_bomb", "orbital_laser", "m_105_stalwart", "b_1_supply_pack"};
    const std::string long_preset_zh = "虫族高难度单刷超级爆炸输出配装预设超长名称测试123456";
    const std::string new_pid = hd2::CreateLoadoutPreset(cfg, long_preset_zh, bug_slots);
    CHECK(!new_pid.empty() && cfg.active_loadout_preset_id == new_pid,
          "CreateLoadoutPreset creates and switches to new preset");
    CHECK(cfg.loadout_presets.size() == 2, "Now have 2 loadout presets");
    CHECK(hd2::RenameLoadoutPreset(cfg, new_pid, "虫族速刷"), "RenameLoadoutPreset succeeds");

    const std::array<std::string, 4> updated_slots = {
        "eagle_500kg_bomb", "orbital_railcannon_strike", "m_105_stalwart", "sh_32_shield_generator_pack"};
    CHECK(hd2::UpdateLoadoutPresetSlots(cfg, new_pid, updated_slots), "UpdateLoadoutPresetSlots succeeds");

    const auto j = hd2::ConfigToJson(cfg);
    bool dump_ok = false;
    try {
        dump_ok = !j.dump(2).empty();
    } catch (...) {
        dump_ok = false;
    }
    CHECK(dump_ok, "LoadoutPreset UTF-8 JSON dumps cleanly without throwing");

    hd2::AppConfig restored = hd2::DefaultConfig();
    hd2::ConfigFromJson(j, restored);
    CHECK(restored.loadout_equip_hotkey_vk == VK_F10 &&
              restored.loadout_equip_step_delay_ms == 240 &&
              restored.loadout_equip_debug_captures,
          "Auto-Equip config fields round-trip cleanly");
    CHECK(restored.loadout_presets.size() == 2 && restored.active_loadout_preset_id == new_pid,
          "LoadoutPresets list and active_loadout_preset_id round-trip cleanly");
    const hd2::LoadoutPreset* active_restored = hd2::GetActiveLoadoutPreset(restored);
    CHECK(active_restored != nullptr &&
              active_restored->name == "虫族速刷" &&
              active_restored->slots == updated_slots,
          "Restored active LoadoutPreset name and 4 slots match");

    // Deleting active preset switches to remaining preset, and deleting the last preset is blocked
    CHECK(hd2::DeleteLoadoutPreset(restored, new_pid), "DeleteLoadoutPreset removes extra preset");
    CHECK(restored.loadout_presets.size() == 1, "One preset remains after deletion");
    CHECK(!hd2::DeleteLoadoutPreset(restored, restored.loadout_presets[0].id),
          "DeleteLoadoutPreset refuses to delete the last remaining preset");
}

void TestOpenKeyHold() {
    hd2::MacroResult result{};
    result.job.code = hd2::StringToCode("URR");
    result.job.call_id = 4;
    CHECK(!result.CanCommitAfter(2), "Failed or superseded inputs never replace the last completed call");
    result.ok = true;
    CHECK(result.CanCommitAfter(2) && !result.CanCommitAfter(4) && !result.CanCommitAfter(5),
          "Only a newly completed call may update history and cooldowns");
    result.job.code.clear();
    CHECK(!result.CanCommitAfter(2), "Menu taps never replace the last completed stratagem");
    hd2::HudCooldownObservation evidence{};
    evidence.matched_stratagem_id = "orbital_laser";
    evidence.kind = hd2::HudRowTimerKind::InboundOrActive;
    CHECK(hd2::IsRecentCallObservation(evidence, "orbital_laser", 1000, 1300) &&
          !hd2::IsRecentCallObservation(evidence, "orbital_laser", 1000, 950) &&
          !hd2::IsRecentCallObservation(evidence, "orbital_laser", 1000, 16001) &&
          !hd2::IsRecentCallObservation(evidence, "resupply", 1000, 1300),
          "Only matching HUD rows captured soon after sending count as follow-up observations");
    evidence.kind = hd2::HudRowTimerKind::Cooldown;
    CHECK(!hd2::IsRecentCallObservation(evidence, "orbital_laser", 1000, 1300), "Unreadable timers are inconclusive");
    evidence.seconds_remaining = 30;
    CHECK(hd2::IsRecentCallObservation(evidence, "orbital_laser", 1000, 1300), "Matching positive timers are reported");
    evidence.kind = hd2::HudRowTimerKind::AirDefenseBlocked;
    CHECK(!hd2::IsRecentCallObservation(evidence, "orbital_laser", 1000, 1300), "AA block is not evidence of deployment");

    using Release = hd2::OpenKeyHold::Release;
    hd2::OpenKeyHold hold;
    auto start_press = [&]() {
        CHECK(hold.Press(), "A fresh physical press starts a new wheel");
        const auto press = hold.Generation();
        hold.Arm(press);
        return press;
    };

    // Both release-to-call and a click followed immediately by UP reach this state.
    const auto first = start_press();
    CHECK(!hold.Press(), "Key repeat preserves the armed press");
    CHECK(hold.Lift(true) == Release::DeferToWheel && hold.WheelHeld(),
          "Release before enqueue keeps the menu open until the selection is resolved");
    CHECK(hold.TransferToMacro(first) == first && first != 0, "Worker inherits the deferred release");
    CHECK(hold.Finish(first) && !hold.Engaged() && !hold.Finish(first), "Worker owes exactly one UP");

    const auto click = start_press();
    CHECK(hold.TransferToMacro(click) == click && !hold.Press(), "Click protects the still-held key");
    CHECK(hold.Lift(false) == Release::DeferToMacro && hold.Finish(click),
          "Release during playback is deferred even after the wheel closes");
    const auto held = start_press();
    CHECK(hold.TransferToMacro(held) == held && !hold.Finish(held) && hold.Engaged(),
          "The player can hold the key beyond playback");
    CHECK(hold.Lift(true) == Release::Pass, "Physical UP after playback passes through");

    const auto old = start_press();
    hold.Lift(true);
    hold.TransferToMacro(old);
    const auto next = start_press();
    CHECK(!hold.Finish(old) && !hold.TransferToMacro(old) && hold.Engaged(),
          "Old cleanup and stale confirmation cannot claim a new physical press");
    CHECK(hold.Lift(true) == Release::DeferToWheel && !hold.Finish(old) && hold.WheelHeld(),
          "Old worker cannot release a newly committed wheel");
    CHECK(hold.TransferToMacro(next) == next && !hold.Finish(old) && hold.Finish(next),
          "Only the second job can release its own held menu");

    start_press();
    CHECK(hold.Lift(true) == Release::DeferToWheel && hold.Finish(0) && !hold.Engaged(),
          "Cancelling in the deadzone returns a deferred UP");
    start_press();
    CHECK(!hold.Finish(0) && hold.Lift(true) == Release::Pass, "Cancelling before lift disarms the guard");
    const auto expired = start_press();
    CHECK(hold.Lift(false) == Release::Pass && !hold.TransferToMacro(expired),
          "Expired guard falls back to reopening the menu");
    CHECK(hold.Press() && hold.Lift(true) == Release::Pass, "Unarmed toggle passes through");
    CHECK(hold.BeginSyntheticHold() && hold.WheelHeld(), "Disruptor pre-open can be transferred");
    const auto synthetic = hold.TransferToMacro(hold.Generation());
    CHECK(synthetic && hold.Reset() && !hold.Finish(synthetic) && !hold.Engaged(),
          "Focus reset releases a synthetic hold once and invalidates pending cleanup");
    CHECK(hd2::AppConfig{}.key_hold_ms == 30 && hd2::AppConfig{}.key_gap_ms == 30,
          "Wheel defaults remain 30 ms for press and gap");
}

void TestMouseOpenKeySupport() {
    std::cout << "--- TestMouseOpenKeySupport ---\n";
    CHECK(hd2::IsBindableMouseButtonVk(VK_MBUTTON), "VK_MBUTTON is bindable mouse open key");
    CHECK(hd2::IsBindableMouseButtonVk(VK_XBUTTON1), "VK_XBUTTON1 is bindable mouse open key");
    CHECK(hd2::IsBindableMouseButtonVk(VK_XBUTTON2), "VK_XBUTTON2 is bindable mouse open key");
    CHECK(!hd2::IsBindableMouseButtonVk(VK_LBUTTON), "VK_LBUTTON is not bindable mouse open key");
    CHECK(!hd2::IsBindableMouseButtonVk(VK_RBUTTON), "VK_RBUTTON is not bindable mouse open key");
    CHECK(!hd2::IsBindableMouseButtonVk(VK_LCONTROL), "VK_LCONTROL is not a mouse button");
    CHECK(!hd2::IsBindableMouseButtonVk(0), "0 is not a bindable mouse button");

    INPUT in{};
    CHECK(hd2::InputEngine::BuildMouseButtonInput(VK_XBUTTON1, false, in) &&
              in.type == INPUT_MOUSE &&
              in.mi.dwFlags == MOUSEEVENTF_XDOWN &&
              in.mi.mouseData == XBUTTON1,
          "BuildMouseButtonInput X1 DOWN");
    CHECK(hd2::InputEngine::BuildMouseButtonInput(VK_XBUTTON1, true, in) &&
              in.type == INPUT_MOUSE &&
              in.mi.dwFlags == MOUSEEVENTF_XUP &&
              in.mi.mouseData == XBUTTON1,
          "BuildMouseButtonInput X1 UP");
    CHECK(hd2::InputEngine::BuildMouseButtonInput(VK_XBUTTON2, false, in) &&
              in.type == INPUT_MOUSE &&
              in.mi.dwFlags == MOUSEEVENTF_XDOWN &&
              in.mi.mouseData == XBUTTON2,
          "BuildMouseButtonInput X2 DOWN");
    CHECK(hd2::InputEngine::BuildMouseButtonInput(VK_XBUTTON2, true, in) &&
              in.type == INPUT_MOUSE &&
              in.mi.dwFlags == MOUSEEVENTF_XUP &&
              in.mi.mouseData == XBUTTON2,
          "BuildMouseButtonInput X2 UP");
    CHECK(hd2::InputEngine::BuildMouseButtonInput(VK_MBUTTON, false, in) &&
              in.type == INPUT_MOUSE &&
              in.mi.dwFlags == MOUSEEVENTF_MIDDLEDOWN &&
              in.mi.mouseData == 0,
          "BuildMouseButtonInput MMB DOWN");
    CHECK(hd2::InputEngine::BuildMouseButtonInput(VK_MBUTTON, true, in) &&
              in.type == INPUT_MOUSE &&
              in.mi.dwFlags == MOUSEEVENTF_MIDDLEUP &&
              in.mi.mouseData == 0,
          "BuildMouseButtonInput MMB UP");
    CHECK(!hd2::InputEngine::BuildMouseButtonInput(VK_LBUTTON, false, in),
          "BuildMouseButtonInput rejects VK_LBUTTON");
    CHECK(!hd2::InputEngine::BuildMouseButtonInput(VK_RBUTTON, false, in),
          "BuildMouseButtonInput rejects VK_RBUTTON");
    CHECK(!hd2::InputEngine::BuildMouseButtonInput(VK_LCONTROL, false, in),
          "BuildMouseButtonInput rejects keyboard VK");

    // Config JSON round-trip for mouse side/middle button open_key_vk
    for (UINT vk : {static_cast<UINT>(VK_XBUTTON1), static_cast<UINT>(VK_XBUTTON2), static_cast<UINT>(VK_MBUTTON)}) {
        hd2::AppConfig cfg = hd2::DefaultConfig();
        cfg.open_key_vk = vk;
        const auto j = hd2::ConfigToJson(cfg);
        hd2::AppConfig loaded = hd2::DefaultConfig();
        hd2::ConfigFromJson(j, loaded);
        CHECK(loaded.open_key_vk == vk, "open_key_vk mouse button round-trips cleanly");
    }

    // Invalid/unsafe LMB/RMB open_key_vk values fall back to VK_LCONTROL
    for (UINT bad_vk : {0u, static_cast<UINT>(VK_LBUTTON), static_cast<UINT>(VK_RBUTTON)}) {
        hd2::AppConfig loaded = hd2::DefaultConfig();
        hd2::ConfigFromJson(nlohmann::json{{"open_key_vk", bad_vk}}, loaded);
        CHECK(loaded.open_key_vk == VK_LCONTROL, "Invalid open_key_vk falls back to VK_LCONTROL");
    }

    // Custom confirm key (TriggerMode::CustomKey) mouse side/middle button matching & config persistence
    CHECK(hd2::InputEngine::MatchesMouseConfirmTrigger(hd2::TriggerMode::CustomKey, VK_XBUTTON1, VK_XBUTTON1),
          "CustomKey matches VK_XBUTTON1");
    CHECK(hd2::InputEngine::MatchesMouseConfirmTrigger(hd2::TriggerMode::CustomKey, VK_XBUTTON2, VK_XBUTTON2),
          "CustomKey matches VK_XBUTTON2");
    CHECK(hd2::InputEngine::MatchesMouseConfirmTrigger(hd2::TriggerMode::CustomKey, VK_MBUTTON, VK_MBUTTON),
          "CustomKey matches VK_MBUTTON");
    CHECK(!hd2::InputEngine::MatchesMouseConfirmTrigger(hd2::TriggerMode::CustomKey, VK_XBUTTON1, VK_XBUTTON2),
          "CustomKey does not match wrong mouse side button");
    CHECK(!hd2::InputEngine::MatchesMouseConfirmTrigger(hd2::TriggerMode::CustomKey, VK_SPACE, VK_XBUTTON1),
          "CustomKey keyboard VK does not match mouse buttons");
    CHECK(!hd2::InputEngine::MatchesMouseConfirmTrigger(hd2::TriggerMode::CustomKey, VK_LBUTTON, VK_LBUTTON),
          "CustomKey does not treat LMB as custom bindable mouse button");
    CHECK(hd2::InputEngine::MatchesMouseConfirmTrigger(hd2::TriggerMode::MouseX1, VK_SPACE, VK_XBUTTON1),
          "Dedicated MouseX1 trigger still matches VK_XBUTTON1");

    for (UINT vk : {static_cast<UINT>(VK_XBUTTON1), static_cast<UINT>(VK_XBUTTON2), static_cast<UINT>(VK_MBUTTON)}) {
        hd2::AppConfig cfg = hd2::DefaultConfig();
        cfg.trigger_mode = hd2::TriggerMode::CustomKey;
        cfg.trigger_custom_vk = vk;
        const auto j = hd2::ConfigToJson(cfg);
        hd2::AppConfig loaded = hd2::DefaultConfig();
        hd2::ConfigFromJson(j, loaded);
        CHECK(loaded.trigger_mode == hd2::TriggerMode::CustomKey && loaded.trigger_custom_vk == vk,
              "trigger_custom_vk mouse button round-trips cleanly");
    }
    for (UINT bad_vk : {0u, static_cast<UINT>(VK_LBUTTON), static_cast<UINT>(VK_RBUTTON)}) {
        hd2::AppConfig loaded = hd2::DefaultConfig();
        hd2::ConfigFromJson(nlohmann::json{{"trigger_custom_vk", bad_vk}}, loaded);
        CHECK(loaded.trigger_custom_vk == VK_SPACE, "Invalid trigger_custom_vk falls back to VK_SPACE");
    }

    // ToggleCancelClose job acceptance: empty code allowed ONLY for TapToggleOpenKey.
    {
        hd2::MacroJob cancel_toggle{};
        cancel_toggle.open_action = hd2::MacroOpenAction::TapToggleOpenKey;
        CHECK(hd2::InputEngine::ShouldAcceptMacroJob(cancel_toggle),
              "Empty-code TapToggleOpenKey (ToggleCancelClose) job is accepted");

        hd2::MacroJob empty_hold{};
        empty_hold.open_action = hd2::MacroOpenAction::HoldOpenKeyDuring;
        CHECK(!hd2::InputEngine::ShouldAcceptMacroJob(empty_hold),
              "Empty-code HoldOpenKeyDuring job is rejected");

        hd2::MacroJob empty_open{};
        empty_open.open_action = hd2::MacroOpenAction::NoneMenuAlreadyOpen;
        CHECK(!hd2::InputEngine::ShouldAcceptMacroJob(empty_open),
              "Empty-code NoneMenuAlreadyOpen job is rejected");

        hd2::MacroJob normal_job{};
        normal_job.code = {hd2::Direction::Up, hd2::Direction::Down};
        normal_job.open_action = hd2::MacroOpenAction::HoldOpenKeyDuring;
        CHECK(hd2::InputEngine::ShouldAcceptMacroJob(normal_job),
              "Non-empty direction macro job is accepted");
    }
}

void TestUpdater(const std::filesystem::path& repo) {
    std::cout << "--- TestUpdater ---\n";

    // 1. SemVer parsing & comparison
    {
        const auto v132 = hd2::ParseSemVer("v1.3.2");
        CHECK(v132.valid && v132.major == 1 && v132.minor == 3 && v132.patch == 2 && !v132.prerelease,
              "ParseSemVer parses v1.3.2");
        const auto v13 = hd2::ParseSemVer("1.3");
        CHECK(v13.valid && v13.ToString() == "1.3.0", "ParseSemVer normalizes 2-part 1.3 -> 1.3.0");
        const auto vrc = hd2::ParseSemVer("v1.4.0-rc1");
        CHECK(vrc.valid && vrc.prerelease && hd2::CompareSemVer(vrc, hd2::ParseSemVer("1.4.0")) < 0,
              "Prerelease compares lower than final release");
        CHECK(!hd2::ParseSemVer("").valid, "Empty string rejected by ParseSemVer");
        CHECK(!hd2::ParseSemVer("v1.").valid, "Trailing dot rejected by ParseSemVer");
        CHECK(!hd2::ParseSemVer("not-a-ver").valid, "Garbage string rejected by ParseSemVer");

        CHECK(!hd2::IsNewerVersion("1.3.2", "v1.3.2"), "Same version is not newer");
        CHECK(!hd2::IsNewerVersion("1.3.2", "v1.3.1"), "Older patch is not newer");
        CHECK(hd2::IsNewerVersion("1.3.2", "v1.3.3"), "Higher patch is newer");
        CHECK(hd2::IsNewerVersion("1.3.2", "v1.3.10"), "Multi-digit patch 1.3.10 > 1.3.2");
        CHECK(hd2::IsNewerVersion("1.3.2", "v1.4.0"), "Higher minor is newer");
        CHECK(hd2::IsNewerVersion("1.3.2", "v2.0.0"), "Higher major is newer");
    }

    // 2. Trusted GitHub URL allow-list
    {
        CHECK(hd2::IsTrustedGitHubUrl("https://api.github.com/repos/MiaoMiaoChongChong/HD2StratagemWheel/releases/latest"),
              "Allows api.github.com");
        CHECK(hd2::IsTrustedGitHubUrl("https://github.com/MiaoMiaoChongChong/HD2StratagemWheel/releases/download/v1.3.2/a.zip"),
              "Allows github.com");
        CHECK(hd2::IsTrustedGitHubUrl("https://objects.githubusercontent.com/github-production-release-asset/123"),
              "Allows objects.githubusercontent.com");
        CHECK(hd2::IsTrustedGitHubUrl("https://release-assets.githubusercontent.com/foo/bar.zip"),
              "Allows release-assets.githubusercontent.com");
        CHECK(hd2::IsTrustedGitHubUrl("https://github.com:443/a/b"),
              "Allows explicit :443 on github.com");
        CHECK(!hd2::IsTrustedGitHubUrl("http://github.com/MiaoMiaoChongChong/HD2StratagemWheel"),
              "Rejects plain HTTP");
        CHECK(!hd2::IsTrustedGitHubUrl("https://github.com.evil.com/payload.zip"),
              "Rejects suffix-spoofed domain");
        CHECK(!hd2::IsTrustedGitHubUrl("https://github.com:pass@evil.com/payload.zip"),
              "Rejects userinfo@evil.com authority spoofing");
        CHECK(!hd2::IsTrustedGitHubUrl("https://github.com:8443/payload.zip"),
              "Rejects non-443 port");
        CHECK(!hd2::IsTrustedGitHubUrl("https://raw.githubusercontent.com/attacker/repo/main/a.zip"),
              "Rejects raw.githubusercontent.com (not a release host)");
        CHECK(!hd2::IsTrustedGitHubUrl("https://gist.githubusercontent.com/attacker/123/raw/a.zip"),
              "Rejects gist.githubusercontent.com");
        CHECK(!hd2::IsTrustedGitHubUrl("file:///C:/Windows/System32/cmd.exe"),
              "Rejects file:// URI");
    }

    // 3. GitHub Release JSON parsing & SHA-256 fallback extraction
    {
        const std::string sample_json = R"json({
            "tag_name": "v1.3.3",
            "name": "HD2StratagemWheel v1.3.3 — Auto Updater",
            "draft": false,
            "prerelease": false,
            "html_url": "https://github.com/MiaoMiaoChongChong/HD2StratagemWheel/releases/tag/v1.3.3",
            "published_at": "2026-12-18T10:00:00Z",
            "body": "### Checksum\n- **SHA256**：`AABBCCDD00112233445566778899AABBCCDDEEFF00112233445566778899AABB`\n",
            "assets": [
                {
                    "name": "notes.txt",
                    "size": 100,
                    "browser_download_url": "https://github.com/MiaoMiaoChongChong/HD2StratagemWheel/releases/download/v1.3.3/notes.txt"
                },
                {
                    "name": "HD2StratagemWheel-v1.3.3-win64.zip",
                    "size": 601234,
                    "digest": "sha256:5944e8da70ec325d8825cdeb9cf258f22a47db381d6ba4a813e6808a2ec33872",
                    "browser_download_url": "https://github.com/MiaoMiaoChongChong/HD2StratagemWheel/releases/download/v1.3.3/HD2StratagemWheel-v1.3.3-win64.zip"
                }
            ]
        })json";

        hd2::ReleaseInfo rel{};
        std::string err;
        CHECK(hd2::ParseGitHubReleaseJson(sample_json, rel, err), "ParseGitHubReleaseJson succeeds on valid release");
        CHECK(rel.tag_name == "v1.3.3" && rel.version == "1.3.3", "Release tag & normalized version parsed");
        CHECK(rel.asset_name == "HD2StratagemWheel-v1.3.3-win64.zip", "Selects win64 ZIP asset");
        CHECK(rel.asset_size == 601234, "Parses asset size");
        CHECK(rel.sha256 == "5944e8da70ec325d8825cdeb9cf258f22a47db381d6ba4a813e6808a2ec33872",
              "Prefers authoritative GitHub asset digest SHA-256");

        // Fallback to SHA-256 in body when asset digest is absent
        const std::string body_sha = hd2::ExtractSha256FromReleaseBody(rel.body);
        CHECK(body_sha == "aabbccdd00112233445566778899aabbccddeeff00112233445566778899aabb",
              "Extracts fallback SHA-256 from release body markdown");

        // Reject prerelease
        hd2::ReleaseInfo pre{};
        CHECK(!hd2::ParseGitHubReleaseJson(R"({"tag_name":"v1.4.0-beta1","prerelease":true,"draft":false})", pre, err),
              "Rejects prerelease JSON");
    }

    // 4. Config auto_check_updates_on_start round-trip
    {
        hd2::AppConfig def = hd2::DefaultConfig();
        CHECK(def.auto_check_updates_on_start, "auto_check_updates_on_start defaults to true");
        def.auto_check_updates_on_start = false;
        const auto j = hd2::ConfigToJson(def);
        hd2::AppConfig loaded = hd2::DefaultConfig();
        hd2::ConfigFromJson(j, loaded);
        CHECK(!loaded.auto_check_updates_on_start, "auto_check_updates_on_start persists false through JSON");
    }

    // 5. SHA-256 hashing (known NIST/standard vector + real release zip if present)
    std::error_code ec;
    const auto root_tmp = std::filesystem::temp_directory_path(ec) / L"hd2_upd_test_战备更新";
    std::filesystem::remove_all(root_tmp, ec);
    std::filesystem::create_directories(root_tmp, ec);

    {
        const auto vec_file = root_tmp / L"hello.txt";
        {
            std::ofstream ofs(vec_file, std::ios::binary | std::ios::trunc);
            ofs.write("hello world", 11);
        }
        std::string hex;
        std::string err;
        CHECK(hd2::ComputeFileSha256Hex(vec_file, hex, err), "ComputeFileSha256Hex succeeds on sample file");
        CHECK(hex == "b94d27b9934d3e08a52e52d7da7dabfac484efe37a5380ee9088f7ace2efcde9",
              "SHA-256 of 'hello world' matches standard test vector");
    }

    // 6. End-to-end safe extraction, custom stratagem merge, and atomic apply under Chinese paths
    const auto real_zip = repo / L"release" / L"HD2StratagemWheel-v1.3.2-win64.zip";
    if (std::filesystem::is_regular_file(real_zip, ec) && !ec) {
        std::string zip_sha;
        std::string err;
        CHECK(hd2::ComputeFileSha256Hex(real_zip, zip_sha, err), "ComputeFileSha256Hex succeeds on real release zip");
        CHECK(zip_sha == "5944e8da70ec325d8825cdeb9cf258f22a47db381d6ba4a813e6808a2ec33872",
              "Real v1.3.2 release zip SHA-256 matches published checksum");

        const auto staging_dir = root_tmp / L"staging_目录";
        const auto extract_dir = staging_dir / L"extracted";
        std::filesystem::create_directories(staging_dir, ec);

        CHECK(hd2::ExtractZipSafely(real_zip, extract_dir, nullptr, err),
              "ExtractZipSafely extracts real release zip into Unicode path");

        std::filesystem::path payload_root;
        CHECK(hd2::LocateExtractedPayloadRoot(extract_dir, payload_root, err),
              "LocateExtractedPayloadRoot validates nested HD2StratagemWheel.exe + ui/index.html");

        // Merge user custom stratagem into staged data/stratagems.json
        hd2::StratagemDatabase user_db;
        hd2::StratagemEntry custom{};
        custom.name_zh = "测试自定义战备";
        custom.name_en = "Test Custom Stratagem";
        custom.code = {hd2::Direction::Up, hd2::Direction::Left, hd2::Direction::Right, hd2::Direction::Down};
        custom.color = hd2::StratagemColor::Red;
        custom.source = "custom";
        user_db.UpsertCustom(custom);

        hd2::StratagemDatabase staged_db;
        const auto staged_db_path = payload_root / L"data" / L"stratagems.json";
        CHECK(staged_db.LoadFromFile(staged_db_path, err), "Staged stratagems.json loads cleanly");
        staged_db.PreserveCustomEntriesFrom(user_db);
        CHECK(staged_db.SaveToFile(staged_db_path, err), "Merged stratagems.json saves cleanly");

        // Prepare mock install folder with user config.json & cached icon that must survive replacement
        const auto install_dir = root_tmp / L"安装目录_HD2";
        const auto exe_dst = install_dir / L"HD2StratagemWheel.exe";
        std::filesystem::create_directories(install_dir / L"data" / L"icon_cache", ec);
        std::filesystem::create_directories(install_dir / L"ui", ec);
        {
            std::ofstream ofs(exe_dst, std::ios::binary);
            ofs << "OLD_EXE_STUB";
        }
        {
            std::ofstream ofs(install_dir / L"ui" / L"index.html", std::ios::binary);
            ofs << "OLD_UI";
        }
        {
            std::ofstream ofs(install_dir / L"config.json", std::ios::binary);
            ofs << "{\"sentinel_user_cfg\":true}";
        }
        {
            std::ofstream ofs(install_dir / L"data" / L"icon_cache" / L"eagle.png", std::ios::binary);
            ofs << "PNG_ICON_CACHE_BYTES";
        }

        CHECK(hd2::IsDirectoryWritable(install_dir), "IsDirectoryWritable returns true for temp Unicode install dir");

        std::filesystem::path script_path;
        std::filesystem::path plan_path;
        CHECK(hd2::WriteApplyUpdateArtifacts(staging_dir, payload_root, install_dir, exe_dst,
                                             0 /*no pid wait*/, "1.3.2", false /*no relaunch*/,
                                             script_path, plan_path, err),
              "WriteApplyUpdateArtifacts generates apply_update.ps1 & update_plan.json");

        // Run generated apply_update.ps1 synchronously and verify atomic replacement + preservation
        std::wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" +
                           script_path.wstring() + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        const bool launched = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != FALSE;
        CHECK(launched, "Generated apply_update.ps1 executes cleanly");
        if (launched) {
            WaitForSingleObject(pi.hProcess, 30000);
            DWORD exit_code = 1;
            GetExitCodeProcess(pi.hProcess, &exit_code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            CHECK(exit_code == 0, "apply_update.ps1 exits with code 0");
        }

        CHECK(std::filesystem::file_size(exe_dst, ec) > 64u * 1024u,
              "Updated HD2StratagemWheel.exe replaced old stub in Unicode install path");
        CHECK(std::filesystem::file_size(install_dir / L"ui" / L"index.html", ec) > 10000u,
              "Updated ui/index.html replaced old UI");

        // Verify user config.json & icon cache survived untouched
        {
            std::ifstream ifs(install_dir / L"config.json", std::ios::binary);
            std::string cfg_txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            CHECK(cfg_txt == "{\"sentinel_user_cfg\":true}", "User config.json preserved untouched across update");
        }
        {
            std::ifstream ifs(install_dir / L"data" / L"icon_cache" / L"eagle.png", std::ios::binary);
            std::string ic_txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            CHECK(ic_txt == "PNG_ICON_CACHE_BYTES", "User icon cache preserved untouched across update");
        }

        // Verify custom stratagem survived in updated data/stratagems.json
        hd2::StratagemDatabase post_db;
        CHECK(post_db.LoadFromFile(install_dir / L"data" / L"stratagems.json", err),
              "Post-update stratagems.json loads cleanly");
        CHECK(post_db.FindById("test_custom_stratagem") != nullptr,
              "User custom stratagem preserved in updated data/stratagems.json");
        CHECK(post_db.Entries().size() >= 60,
              "Updated data/stratagems.json retains full built-in Wiki stratagems");
    }

    // 7. Zip Slip path traversal defense
    {
        const auto slip_dir = root_tmp / L"zipslip_check";
        const auto slip_zip = slip_dir / L"evil.zip";
        const auto slip_dest = slip_dir / L"extracted";
        std::filesystem::create_directories(slip_dir, ec);

        // Create a zip containing "../escaped.txt" via .NET ZipArchive
        const auto mk_script = slip_dir / L"make_evil_zip.ps1";
        {
            std::ofstream ofs(mk_script, std::ios::binary | std::ios::trunc);
            static constexpr unsigned char kBom[3] = {0xEF, 0xBB, 0xBF};
            ofs.write(reinterpret_cast<const char*>(kBom), 3);
            ofs << "Add-Type -AssemblyName System.IO.Compression\r\n"
                << "Add-Type -AssemblyName System.IO.Compression.FileSystem\r\n"
                << "$z = [System.IO.Compression.ZipFile]::Open('" << hd2::WideToUtf8(slip_zip.wstring()) << "', [System.IO.Compression.ZipArchiveMode]::Create)\r\n"
                << "$e = $z.CreateEntry('../escaped.txt')\r\n"
                << "$w = New-Object System.IO.StreamWriter($e.Open())\r\n"
                << "$w.Write('pwned')\r\n"
                << "$w.Dispose()\r\n"
                << "$z.Dispose()\r\n";
        }
        std::wstring mk_cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" +
                              mk_script.wstring() + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, mk_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 15000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }

        if (std::filesystem::is_regular_file(slip_zip, ec) && !ec) {
            std::string slip_err;
            CHECK(!hd2::ExtractZipSafely(slip_zip, slip_dest, nullptr, slip_err),
                  "ExtractZipSafely rejects Zip Slip path traversal entry");
            CHECK(!std::filesystem::exists(slip_dir / L"escaped.txt", ec),
                  "Zip Slip file was never written outside destination directory");
        }
    }

    std::filesystem::remove_all(root_tmp, ec);
}

void TestLowRiskReliabilityFixes() {
    std::cout << "--- TestLowRiskReliabilityFixes ---\n";

    // 1. ConfigFromJson null & mismatched-type resilience
    {
        hd2::AppConfig cfg = hd2::DefaultConfig();
        nlohmann::json dirty = {
            {"open_key_vk", nullptr},
            {"key_hold_ms", "not_a_number"},
            {"only_in_game", nullptr},
            {"wheel_scale", nullptr},
            {"pin_mission_sectors", 123},
            {"crosshair", {{"enabled", nullptr}, {"opacity", "bad"}, {"offset_x", nullptr}}},
            {"custom_slots", nlohmann::json::array({{{"stratagem_id", nullptr}, {"hotkey_vk", nullptr}, {"hotkey_enabled", "yes"}}})},
            {"loadout_anchor_rect", {{"x", nullptr}, {"y", "bad"}, {"w", 64}, {"h", 64}}},
            {"loadout_presets", nlohmann::json::array({{{"id", nullptr}, {"name", nullptr}}})},
        };
        bool threw = false;
        try {
            hd2::ConfigFromJson(dirty, cfg);
        } catch (...) {
            threw = true;
        }
        CHECK(!threw, "ConfigFromJson survives null and mismatched-type JSON fields without throwing");
        CHECK(cfg.open_key_vk == VK_LCONTROL, "ConfigFromJson keeps default open_key_vk on null");
        CHECK(cfg.only_in_game == true, "ConfigFromJson keeps default only_in_game on null");
        CHECK(cfg.loadout_anchor_rect.w == 64 && cfg.loadout_anchor_rect.x == 0,
              "ConfigFromJson parses valid sibling fields alongside nulls");
    }

    // 2. ConfigFromJson active_profile_id switch + partial profile-scoped field does not clobber target profile
    {
        hd2::AppConfig cfg = hd2::DefaultConfig();
        cfg.wheel_source_mode = hd2::WheelSourceMode::DynamicHud;
        cfg.pin_mission_sectors = false;
        cfg.loadout_slots = {"eagle_500kg_bomb", "", "", ""};
        hd2::SyncActiveFieldsToProfile(cfg);
        const std::string p1 = cfg.active_profile_id;

        const std::string p2 = hd2::CreateProfileFromActive(cfg, "Bots");
        cfg.wheel_source_mode = hd2::WheelSourceMode::Loadout4Plus6;
        cfg.pin_mission_sectors = false;
        cfg.loadout_slots = {"orbital_laser", "", "", ""};
        hd2::SyncActiveFieldsToProfile(cfg);

        CHECK(hd2::SwitchActiveProfile(cfg, p1), "SwitchActiveProfile back to p1 succeeds");
        nlohmann::json partial_switch = {
            {"active_profile_id", p2},
            {"pin_mission_sectors", true},
        };
        hd2::ConfigFromJson(partial_switch, cfg);
        CHECK(cfg.active_profile_id == p2, "Partial switch updates active_profile_id to p2");
        CHECK(cfg.pin_mission_sectors == true, "Partial switch applies explicit pin_mission_sectors override");
        CHECK(cfg.wheel_source_mode == hd2::WheelSourceMode::Loadout4Plus6,
              "Partial switch preserves target profile wheel_source_mode (not clobbered by p1)");
        CHECK(cfg.loadout_slots[0] == "orbital_laser",
              "Partial switch preserves target profile loadout_slots (not clobbered by p1)");
    }

    {
        auto cfg = hd2::DefaultConfig();
        const std::string first = cfg.active_profile_id;
        const auto second = hd2::CreateProfileFromActive(cfg, "Second");
        auto legacy = hd2::ConfigToJson(cfg);
        for (auto& profile : legacy["profiles"]) profile.erase("wheel");
        legacy["key_hold_ms"] = 36;
        legacy["hud_settle_delay_ms"] = 125;
        legacy["wheel_mouse_sensitivity"] = 0.6f;
        legacy["loadout_scan_hotkey_vk"] = VK_F6;
        auto restored = hd2::DefaultConfig();
        hd2::ConfigFromJson(legacy, restored);
        CHECK(restored.key_hold_ms == 36 && restored.hud_settle_delay_ms == 125 &&
              restored.wheel_mouse_sensitivity == 0.6f && restored.loadout_scan_hotkey_vk == VK_F6,
              "Legacy profiles inherit shared timing, sensitivity and hotkeys");
        hd2::ConfigFromJson({{"active_profile_id", first}, {"key_gap_ms", 42}, {"wheel_scale", 1.3f},
                             {"hud_cache_policy", "strict"}, {"loadout_scan_hotkey_vk", VK_F7}}, restored);
        CHECK(restored.key_hold_ms == 36 && restored.key_gap_ms == 42 && restored.hud_settle_delay_ms == 125,
              "Legacy inactive profiles inherit settings before a partial profile change");
        auto reloaded = hd2::DefaultConfig();
        hd2::ConfigFromJson(hd2::ConfigToJson(restored), reloaded);
        CHECK(hd2::SwitchActiveProfile(reloaded, second) && reloaded.key_gap_ms == 30 &&
              reloaded.wheel_scale == 1.0f && reloaded.loadout_scan_hotkey_vk == VK_F6 &&
              reloaded.hud_cache_policy == hd2::HudCachePolicy::Smart, "Second profile retains independent preferences");
        CHECK(hd2::SwitchActiveProfile(reloaded, first) && reloaded.key_gap_ms == 42 &&
              reloaded.wheel_scale == 1.3f && reloaded.loadout_scan_hotkey_vk == VK_F7 &&
              reloaded.hud_cache_policy == hd2::HudCachePolicy::Strict, "Profile preferences survive a round trip");
    }

    // 3. MergeWikiCargoJson survives null fields in Cargo rows
    {
        nlohmann::json rows = nlohmann::json::array();
        for (int i = 0; i < 22; ++i) {
            rows.push_back({
                {"title", {
                    {"title", "Test Stratagem " + std::to_string(i)},
                    {"_pageName", nullptr},
                    {"stratagem code", "<img alt=\"Stratagem Arrow Up\"/><img alt=\"Stratagem Arrow Down\"/><img alt=\"Stratagem Arrow Left\"/><img alt=\"Stratagem Arrow Right\"/>"},
                    {"stratagem type", (i % 2 == 0) ? nlohmann::json(nullptr) : nlohmann::json("Orbital")},
                    {"permit type", nullptr},
                    {"base cooldown", nullptr},
                    {"image", nullptr},
                }}
            });
        }
        hd2::StratagemDatabase test_db;
        const auto mres = test_db.MergeWikiCargoJson(nlohmann::json{{"cargoquery", std::move(rows)}}.dump());
        CHECK(mres.ok, "MergeWikiCargoJson succeeds when optional Cargo fields are null");
        CHECK(mres.added_count == 22, "MergeWikiCargoJson parses all 22 rows with null optional fields");
    }

    // 4. Gamepad stick coalescing preserves zero <-> non-zero flick transitions
    {
        CHECK(!hd2::GamepadEngine::CanCoalesceStickVectors(0.0f, -0.95f, 0.0f, 0.0f),
              "Stick coalescing never lets (0,0) overwrite a pending non-zero flick");
        CHECK(!hd2::GamepadEngine::CanCoalesceStickVectors(0.0f, 0.0f, 0.0f, -0.95f),
              "Stick coalescing preserves zero -> non-zero transition");
        CHECK(hd2::GamepadEngine::CanCoalesceStickVectors(0.2f, -0.8f, 0.3f, -0.9f),
              "Stick coalescing still merges consecutive non-zero motion samples");
        CHECK(hd2::GamepadEngine::CanCoalesceStickVectors(0.0f, 0.0f, 0.0f, 0.0f),
              "Stick coalescing merges consecutive zero samples");
    }

    // 5. Mission pinned-sector rules (fuzzy_repaired excluded; ABCD->ABEF resets; AB->ABCD does NOT reset)
    {
        hd2::WheelItem clean_red{};
        clean_red.stratagem_id = "eagle_500kg_bomb";
        clean_red.color = hd2::StratagemColor::Red;
        clean_red.db_verified = true;
        CHECK(hd2::IsPinnableMissionStratagem(clean_red), "Clean DB-verified Red stratagem is pinnable");

        hd2::WheelItem fuzzy_red = clean_red;
        fuzzy_red.fuzzy_repaired = true;
        CHECK(!hd2::IsPinnableMissionStratagem(fuzzy_red),
              "Fuzzy-repaired guess is excluded from permanent mission pinning");

        hd2::WheelItem hellbomb{};
        hellbomb.stratagem_id = "hellbomb";
        hellbomb.color = hd2::StratagemColor::Yellow;
        hellbomb.db_verified = true;
        CHECK(!hd2::IsPinnableMissionStratagem(hellbomb), "Contextual Yellow Hellbomb is not pinned");

        CHECK(!hd2::ShouldResetMissionPins(/*existing=*/2, /*live=*/4, /*overlap=*/2, /*brand_new=*/2),
              "Same-mission CD recovery (AB -> ABCD) does NOT falsely reset pins");
        CHECK(!hd2::ShouldResetMissionPins(/*existing=*/3, /*live=*/5, /*overlap=*/3, /*brand_new=*/2),
              "Same-mission bonus free stratagem (ABC -> ABCDE) does NOT falsely reset pins");
        CHECK(hd2::ShouldResetMissionPins(/*existing=*/4, /*live=*/4, /*overlap=*/2, /*brand_new=*/2),
              "New mission 2-stratagem swap (ABCD -> ABEF) resets mission pins");
        CHECK(hd2::ShouldResetMissionPins(/*existing=*/4, /*live=*/4, /*overlap=*/0, /*brand_new=*/4),
              "New mission full loadout swap (ABCD -> EFGH) resets mission pins");

        // Reinforce cooldown exemption & pinned-sector merge behavior
        hd2::WheelItem reinforce{};
        reinforce.stratagem_id = "reinforce";
        reinforce.code = hd2::StringToCode("UDRLU");
        reinforce.color = hd2::StratagemColor::Yellow;
        reinforce.db_verified = true;

        hd2::WheelItem resupply{};
        resupply.stratagem_id = "resupply";
        resupply.code = hd2::StringToCode("DDUR");
        resupply.color = hd2::StratagemColor::Yellow;
        resupply.db_verified = true;

        CHECK(hd2::IsCooldownExemptStratagem(reinforce), "Reinforce is exempt from cooldown lockout");
        CHECK(!hd2::IsCooldownExemptStratagem(resupply), "Resupply is NOT exempt from cooldown lockout");
        CHECK(!hd2::IsCooldownExemptStratagem(clean_red), "Red stratagem is NOT exempt from cooldown lockout");
        CHECK(!hd2::IsCooldownExemptStratagem(hellbomb), "Hellbomb is NOT exempt from cooldown lockout");

        hd2::WheelItem reinforce_cd = reinforce;
        reinforce_cd.on_cooldown = true;
        hd2::WheelItem resupply_cd = resupply;
        resupply_cd.on_cooldown = true;
        hd2::WheelItem red_cd = clean_red;
        red_cd.on_cooldown = true;
        CHECK(!hd2::IsWheelItemBlockedByCooldown(reinforce_cd),
              "Reinforce stays callable even if on_cooldown flag is set");
        CHECK(hd2::IsWheelItemBlockedByCooldown(resupply_cd),
              "Resupply is blocked when on_cooldown flag is set");
        CHECK(hd2::IsWheelItemBlockedByCooldown(red_cd),
              "Red stratagem is blocked when on_cooldown flag is set");

        std::vector<hd2::WheelItem> pinned_items;
        uint64_t pinned_tick = 0;

        // 1. Initial scan sees Reinforce, Resupply, 500kg, and Hellbomb.
        const auto m1 = hd2::MergePinnedMissionWheelItems(
            pinned_items, pinned_tick, {reinforce, resupply, clean_red, hellbomb}, 1000);
        CHECK(pinned_items.size() == 3, "Initial merge pins Reinforce, Resupply, and 500kg");
        CHECK(m1.size() == 4 && m1[3].stratagem_id == "hellbomb",
              "Initial merge appends dynamic Hellbomb at index 3");
        CHECK(!m1[0].on_cooldown && !m1[1].on_cooldown && !m1[2].on_cooldown,
              "Initial merge keeps all visible pinned stratagems ready");

        // 2. All teammates alive (Reinforce absent), Resupply on cooldown, Hellbomb gone.
        const auto m2 = hd2::MergePinnedMissionWheelItems(
            pinned_items, pinned_tick, {clean_red}, 2000);
        CHECK(m2.size() == 3 &&
                  m2[0].stratagem_id == "reinforce" &&
                  m2[1].stratagem_id == "resupply" &&
                  m2[2].stratagem_id == "eagle_500kg_bomb",
              "Second merge preserves pinned sector order and removes one-shot Hellbomb");
        CHECK(!m2[0].on_cooldown,
              "Reinforce stays ready (on_cooldown=false) when absent from live HUD");
        CHECK(m2[1].on_cooldown,
              "Resupply is marked on_cooldown=true when absent from live HUD");
        CHECK(!m2[2].on_cooldown,
              "Visible 500kg remains ready (on_cooldown=false)");

        // 3. Teammate dies (Reinforce reappears), Resupply still on cooldown.
        const auto m3 = hd2::MergePinnedMissionWheelItems(
            pinned_items, pinned_tick, {reinforce, clean_red}, 3000);
        CHECK(m3.size() == 3 &&
                  m3[0].stratagem_id == "reinforce" && !m3[0].on_cooldown &&
                  m3[1].stratagem_id == "resupply" && m3[1].on_cooldown &&
                  m3[2].stratagem_id == "eagle_500kg_bomb" && !m3[2].on_cooldown,
              "Reinforce remains at index 0 and ready when teammate dies");
    }

    // 6. SVG rasterizer rejects blank SVGs and scales percentage width/height SVGs with viewBox
    {
        hd2::BgraImage blank_out;
        const std::string blank_svg =
            "<svg viewBox=\"0 0 64 64\" xmlns=\"http://www.w3.org/2000/svg\"></svg>";
        CHECK(!hd2::WikiIconFetcher::RasterizeSvgToBgra(blank_svg, 96, blank_out),
              "RasterizeSvgToBgra rejects completely empty/blank SVG");

        hd2::BgraImage pct_out;
        const std::string pct_svg =
            "<svg width=\"100%\" height=\"100%\" viewBox=\"0 0 64 64\" xmlns=\"http://www.w3.org/2000/svg\">"
            "<circle cx=\"32\" cy=\"32\" r=\"20\" fill=\"#facc15\"/></svg>";
        CHECK(hd2::WikiIconFetcher::RasterizeSvgToBgra(pct_svg, 96, pct_out) && pct_out.width == 96,
              "RasterizeSvgToBgra renders percentage width/height SVG with viewBox cleanly");
    }

    // 7. Disk-loaded icon cache allows crisp quality upgrade (not locked at 1.0f) while blocking glare downgrades
    {
        const auto tmp_dir = std::filesystem::temp_directory_path() / L"hd2_test_icon_quality";
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        std::filesystem::create_directories(tmp_dir, ec);

        hd2::BgraImage dummy;
        dummy.width = 32;
        dummy.height = 32;
        dummy.bgra.assign(32u * 32u * 4u, 0);
        for (int y = 0; y < 32; ++y) {
            for (int x = 0; x < 32; ++x) {
                const size_t o = (static_cast<size_t>(y) * 32u + static_cast<size_t>(x)) * 4u;
                dummy.bgra[o + 0] = static_cast<uint8_t>((x * 7) & 0xFF);
                dummy.bgra[o + 1] = static_cast<uint8_t>((y * 7) & 0xFF);
                dummy.bgra[o + 2] = 200;
                dummy.bgra[o + 3] = 255;
            }
        }
        hd2::FastScreenCapturer cap;
        std::string serr;
        CHECK(cap.SavePng(dummy, tmp_dir / L"eagle_500kg_bomb.png", serr), "Saved test icon PNG");

        hd2::LoadoutRecognizer rec;
        CHECK(rec.LoadIconCache(cap, tmp_dir) == 1, "LoadIconCache loaded 1 test icon");
        CHECK(!rec.RegisterInGameIcon("eagle_500kg_bomb", dummy, 0.75f),
              "Glare-quality capture (0.75) does not overwrite disk-loaded icon");
        CHECK(rec.RegisterInGameIcon("eagle_500kg_bomb", dummy, 0.96f),
              "Crisp capture (0.96) upgrades disk-loaded icon instead of being locked at 1.0f");
        std::filesystem::remove_all(tmp_dir, ec);
    }
}

void TestCognitiveDisruptor(const std::filesystem::path& repo, const hd2::StratagemDatabase& db) {
    std::cout << "--- TestCognitiveDisruptor ---\n";

    // 1. Pure row acceptance gate (no fake Up placeholders, no swallowed 0.75 non-shadow threshold)
    {
        CHECK(!hd2::HudStratagemRecognizer::ShouldAcceptDisruptorRow(
                  4, /*orig_all_valid=*/false, /*orig_all_strong=*/true, /*orig_any_shadow=*/false,
                  /*using_fallback_grid=*/false, /*orig_min_sc=*/0.85f, /*exact_unmodified_db_match=*/true),
              "Disruptor gate rejects row containing fabricated invalid Up slot even if DB matched");
        CHECK(!hd2::HudStratagemRecognizer::ShouldAcceptDisruptorRow(
                  4, /*orig_all_valid=*/true, /*orig_all_strong=*/false, /*orig_any_shadow=*/false,
                  /*using_fallback_grid=*/false, /*orig_min_sc=*/0.80f, /*exact_unmodified_db_match=*/true),
              "Disruptor gate rejects row with non-strong/weak slot");
        CHECK(!hd2::HudStratagemRecognizer::ShouldAcceptDisruptorRow(
                  4, /*orig_all_valid=*/true, /*orig_all_strong=*/true, /*orig_any_shadow=*/false,
                  /*using_fallback_grid=*/false, /*orig_min_sc=*/0.70f, /*exact_unmodified_db_match=*/false),
              "Disruptor gate preserves strict 0.75 threshold for non-shadow rows (not swallowed by 0.62)");
        CHECK(!hd2::HudStratagemRecognizer::ShouldAcceptDisruptorRow(
                  4, /*orig_all_valid=*/true, /*orig_all_strong=*/true, /*orig_any_shadow=*/false,
                  /*using_fallback_grid=*/true, /*orig_min_sc=*/0.82f, /*exact_unmodified_db_match=*/false),
              "Disruptor gate rejects non-shadow unmatched row on fallback grid");
        CHECK(hd2::HudStratagemRecognizer::ShouldAcceptDisruptorRow(
                  4, /*orig_all_valid=*/true, /*orig_all_strong=*/true, /*orig_any_shadow=*/false,
                  /*using_fallback_grid=*/false, /*orig_min_sc=*/0.78f, /*exact_unmodified_db_match=*/false),
              "Disruptor gate accepts crisp non-shadow scrambled row (>= 0.75)");
        CHECK(hd2::HudStratagemRecognizer::ShouldAcceptDisruptorRow(
                  4, /*orig_all_valid=*/true, /*orig_all_strong=*/true, /*orig_any_shadow=*/true,
                  /*using_fallback_grid=*/true, /*orig_min_sc=*/0.65f, /*exact_unmodified_db_match=*/false),
              "Disruptor gate accepts solid shadow-fallback scrambled row (>= 0.62)");
        CHECK(hd2::HudStratagemRecognizer::ShouldAcceptDisruptorRow(
                  2, /*orig_all_valid=*/true, /*orig_all_strong=*/true, /*orig_any_shadow=*/false,
                  /*using_fallback_grid=*/false, /*orig_min_sc=*/0.85f, /*exact_unmodified_db_match=*/true),
              "Disruptor gate accepts crisp 2-arrow exact unmodified DB match");
        CHECK(!hd2::HudStratagemRecognizer::ShouldAcceptDisruptorRow(
                  2, /*orig_all_valid=*/true, /*orig_all_strong=*/true, /*orig_any_shadow=*/false,
                  /*using_fallback_grid=*/false, /*orig_min_sc=*/0.85f, /*exact_unmodified_db_match=*/false),
              "Disruptor gate rejects unmatched 2-arrow noise");
    }

    // 2. Runtime state machine (no 20s self-renewal, no 25s zombie cache, bypass user_already_aiming on transition)
    {
        hd2::DisruptorRuntimeState st{};
        CHECK(st.CacheMaxAgeMs(1000) == 120000u, "Normal idle cache TTL is 120s");

        // Fresh auto-detected disruptor enters sticky 20s window
        CHECK(st.UpdateFromScan(10000, /*auto=*/true, /*disruptor=*/true) == 1,
              "Fresh auto-disruptor returns +1 (entry)");
        CHECK(st.active_until_tick == 30000u && st.IsStickyActive(29999u),
              "Entry sets 20s sticky deadline");
        st.cached_hud_is_disruptor = true;
        CHECK(st.CacheMaxAgeMs(11000) == 2000u, "Active disruptor cache TTL is 2s");

        // Sticky hold scans without fresh auto_disruptor (e.g. only 1 ready stratagem after leaving range)
        // MUST NOT renew active_until_tick!
        CHECK(st.UpdateFromScan(18000, /*auto=*/false, /*disruptor=*/true) == 0,
              "Sticky hold without fresh auto_disruptor returns 0");
        CHECK(st.active_until_tick == 30000u,
              "Sticky hold does NOT self-renew 20s disruptor timer");
        CHECK(st.UpdateFromScan(28000, /*auto=*/false, /*disruptor=*/true) == 0,
              "Repeated sticky hold near expiry still returns 0");
        CHECK(st.active_until_tick == 30000u,
              "Repeated sticky hold still does NOT extend timer");
        CHECK(!st.IsStickyActive(30001u),
              "Sticky window expires cleanly after 20s without fresh disruptor evidence");

        // Zombie cache guard: 25s after disruptor scan (timer expired!), cached_hud_is_disruptor is still true
        // -> CacheMaxAgeMs MUST stay 2000ms so stale scrambled codes never resurrect as a 120s cache!
        CHECK(st.CacheMaxAgeMs(35000u) == 2000u,
              "Expired sticky window still enforces 2s TTL on stale disruptor-produced cache");

        // Normal post-disruptor scan clears cached_hud_is_disruptor -> restores 120s TTL
        st.cached_hud_is_disruptor = false;
        CHECK(st.CacheMaxAgeMs(36000u) == 120000u,
              "Normal post-disruptor scan restores 120s cache TTL");

        // Immediate clean exit before 20s when >=2 crisp DB+color rows match
        CHECK(st.UpdateFromScan(50000, /*auto=*/true, /*disruptor=*/true) == 1,
              "Re-entering disruptor returns +1");
        CHECK(st.UpdateFromScan(54000, /*auto=*/false, /*disruptor=*/false) == -1,
              "Clean DB scan during sticky window returns -1 (immediate exit)");
        CHECK(st.active_until_tick == 0u && !st.IsStickyActive(54000u),
              "Immediate clean exit clears sticky deadline");

        // Wheel refresh override on disruptor transitions vs normal combat
        CHECK(hd2::DisruptorRuntimeState::ShouldReplaceActiveWheelItems(
                  /*user_already_aiming=*/true, /*active_is_disruptor=*/false, /*incoming_is_disruptor=*/true),
              "Entering disruptor bypasses user_already_aiming so stale normal codes are replaced");
        CHECK(hd2::DisruptorRuntimeState::ShouldReplaceActiveWheelItems(
                  /*user_already_aiming=*/true, /*active_is_disruptor=*/true, /*incoming_is_disruptor=*/false),
              "Leaving disruptor bypasses user_already_aiming so scrambled codes are replaced");
        CHECK(!hd2::DisruptorRuntimeState::ShouldReplaceActiveWheelItems(
                  /*user_already_aiming=*/true, /*active_is_disruptor=*/false, /*incoming_is_disruptor=*/false),
              "Normal combat preserves user_already_aiming anti-bait-and-switch protection");
    }

    // 3. Real 4K HUD end-to-end verification (enter disruptor, immediate exit, 1-row sticky non-renewal, HDR sky)
    const auto dir = repo / L"probe" / L"regression_samples";
    std::error_code ec;
    if (std::filesystem::exists(dir, ec) && !ec) {
        hd2::FastScreenCapturer loader;
        std::string err;

        // 3a & 3b. 2-item normal combat HUD: scrambled enter vs empty DB, and immediate clean exit vs real DB
        hd2::BgraImage two_row_img;
        const auto two_row_png = dir / L"hud_20261213_225130_024_gdi_items2_blobs8.png";
        if (loader.LoadPng(two_row_png, two_row_img, err) && !two_row_img.Empty()) {
            {
                hd2::StratagemDatabase empty_db;
                hd2::HudStratagemRecognizer rec;
                const auto res = rec.Recognize(two_row_img, 3840, 2160, empty_db, /*force_disruptor_mode=*/false);
                CHECK(res.ok && res.auto_disruptor_detected && res.disruptor_detected,
                      "4K 2-row scrambled HUD triggers auto_disruptor_detected & disruptor_detected");
                CHECK(res.items.size() == 2,
                      "4K 2-row scrambled HUD passes through both live scrambled items");
                bool all_marked_live = !res.items.empty();
                for (const auto& it : res.items) {
                    if (it.db_verified || !it.unknown_new) all_marked_live = false;
                }
                CHECK(all_marked_live, "All live scrambled rows are marked unknown_new & !db_verified");
            }
            {
                hd2::HudStratagemRecognizer rec;
                const auto res = rec.Recognize(two_row_img, 3840, 2160, db, /*force_disruptor_mode=*/true);
                CHECK(res.ok && !res.auto_disruptor_detected && !res.disruptor_detected,
                      "4K normal HUD with >=2 crisp exact DB rows immediately exits force_disruptor_mode");
            }
        }

        // 3c. Real 1-item combat HUD under force_disruptor_mode=true:
        //     must hold sticky disruptor_detected=true WITHOUT setting auto_disruptor_detected=true!
        hd2::BgraImage one_row_img;
        const auto one_row_png = dir / L"hud_20261213_225303_071_gdi_items1_blobs7.png";
        if (loader.LoadPng(one_row_png, one_row_img, err) && !one_row_img.Empty()) {
            hd2::HudStratagemRecognizer rec;
            const auto res = rec.Recognize(one_row_img, 3840, 2160, db, /*force_disruptor_mode=*/true);
            CHECK(!res.auto_disruptor_detected,
                  "Real 1-row normal HUD under force_disruptor_mode does NOT set auto_disruptor_detected (breaks self-renewal loop)");
            CHECK(res.disruptor_detected,
                  "Real 1-row normal HUD under force_disruptor_mode still holds sticky disruptor_detected until 20s timeout");
        }

        // 3d. Real 6-item 4K pure-white HDR sky HUD vs empty DB: shadow-fallback scrambled rows still pass through!
        hd2::BgraImage hdr_six_img;
        const auto hdr_six_png = dir / L"hud_20261214_173429_263_gdi_items6_blobs31.png";
        if (loader.LoadPng(hdr_six_png, hdr_six_img, err) && !hdr_six_img.Empty()) {
            hd2::StratagemDatabase empty_db;
            hd2::HudStratagemRecognizer rec;
            const auto res = rec.Recognize(hdr_six_img, 3840, 2160, empty_db, /*force_disruptor_mode=*/false);
            CHECK(res.ok && res.auto_disruptor_detected && res.disruptor_detected,
                  "4K pure-white HDR sky scrambled HUD triggers auto_disruptor_detected");
            CHECK(res.items.size() == 6,
                  "4K pure-white HDR sky scrambled HUD passes through all 6 live scrambled rows");
        }
    }
}

void TestWgcHdrCaptureAndToneMapping() {
    std::cout << "--- TestWgcHdrCaptureAndToneMapping ---\n";

    // Config string backward compatibility ("auto" -> Auto; "hdr", "wgc", legacy "dxgi" -> WgcHdr; "gdi" -> GdiSafe)
    CHECK(hd2::StringToCaptureBackend("auto") == hd2::CaptureBackend::Auto,
          "StringToCaptureBackend maps 'auto' to Auto");
    CHECK(hd2::StringToCaptureBackend("hdr") == hd2::CaptureBackend::WgcHdr,
          "StringToCaptureBackend maps 'hdr' to WgcHdr");
    CHECK(hd2::StringToCaptureBackend("wgc") == hd2::CaptureBackend::WgcHdr,
          "StringToCaptureBackend maps 'wgc' to WgcHdr");
    CHECK(hd2::StringToCaptureBackend("dxgi") == hd2::CaptureBackend::WgcHdr,
          "StringToCaptureBackend migrates legacy 'dxgi' to WgcHdr");
    CHECK(hd2::StringToCaptureBackend("gdi") == hd2::CaptureBackend::GdiSafe,
          "StringToCaptureBackend maps 'gdi' to GdiSafe");
    CHECK(std::string(hd2::CaptureBackendToString(hd2::CaptureBackend::Auto)) == "auto",
          "CaptureBackendToString serializes Auto as 'auto'");
    CHECK(std::string(hd2::CaptureBackendToString(hd2::CaptureBackend::WgcHdr)) == "hdr",
          "CaptureBackendToString serializes WgcHdr as 'hdr'");
    CHECK(std::string(hd2::CaptureBackendToString(hd2::CaptureBackend::GdiSafe)) == "gdi",
          "CaptureBackendToString serializes GdiSafe as 'gdi'");

    // C1-continuous Khronos PBR Neutral HDR tone mapping (k = 0.75f, scale = 1.0f):
    // At sdr_white_nits = 240 (white_scale = 3.0), linear 3.0 = 240 nits (SDR white),
    // real HD2 snow-sky panel = 0.727*3.0, white arrow = 0.948*3.0, shadow = 0.440*3.0.
    const uint8_t s_dark = hd2::ScRgbLinearToSrgb8(0.6f, 240.0f);         // v = 0.20
    const uint8_t s_shadow = hd2::ScRgbLinearToSrgb8(0.440f * 3.0f, 240.0f);
    const uint8_t s_panel = hd2::ScRgbLinearToSrgb8(0.727f * 3.0f, 240.0f);
    const uint8_t s_arrow = hd2::ScRgbLinearToSrgb8(0.948f * 3.0f, 240.0f);
    const uint8_t s_sdr = hd2::ScRgbLinearToSrgb8(3.0f, 240.0f);          // v = 1.00 (240 nits)
    const uint8_t s_mid_hdr = hd2::ScRgbLinearToSrgb8(6.0f, 240.0f);      // v = 2.00 (480 nits)
    const uint8_t s_sky = hd2::ScRgbLinearToSrgb8(12.0f, 240.0f);         // v = 4.00 (960 nits)
    const uint8_t s_sun = hd2::ScRgbLinearToSrgb8(18.0f, 240.0f);         // v = 6.00 (1440 nits)
    const float stage1_thresh = std::clamp(0.28f * (255.0f - static_cast<float>(s_panel)), 2.2f, 32.0f);
    CHECK(s_dark >= 115 && s_dark <= 135, "HDR LUT keeps dark/midtone scenes accurate");
    CHECK(static_cast<float>(s_arrow - s_panel) >= stage1_thresh + 5.0f,
          "HDR LUT gives strong Stage-1 contrast margin on real snow-sky HUD arrows");
    CHECK(s_panel - s_shadow >= 35, "HDR LUT preserves deep arrow drop-shadow contrast");
    CHECK(s_sdr >= 234 && s_sdr <= 245, "HDR LUT keeps SDR white bright & crisp for arrow detector");
    CHECK(s_mid_hdr >= s_sdr + 8, "HDR LUT preserves clear separation between 240 and 480 nits");
    CHECK(s_sky > s_mid_hdr && s_sky < 255, "HDR LUT maps 960 nits without clipping to 255");
    CHECK(s_sun > s_sky && s_sun <= 254, "HDR LUT stays strictly monotonic up to 1440+ nits");
    CHECK(hd2::ScRgbLinearToSrgb8(std::numeric_limits<float>::infinity(), 240.0f) == 255,
          "HDR LUT maps +Inf to 255");
    CHECK(hd2::ScRgbLinearToSrgb8(std::numeric_limits<float>::quiet_NaN(), 240.0f) == 0,
          "HDR LUT maps NaN to 0");

    // Live MTA worker test: verify persistent WGC HDR capture (or clean GDI fallback on SDR) + clean teardown.
    hd2::CaptureFrameResult cold, next, warm;
    bool prepared = false;
    bool region_ok = false;
    bool bad_region_rejected = false;
    bool session_released = false;
    double cold_wall_ms = 0.0;
    double prepare_ms = 0.0;
    double warm_wall_ms = 0.0;
    std::thread worker([&]() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            hd2::FastScreenCapturer cap;
            using Clock = std::chrono::steady_clock;
            auto elapsed = [](Clock::time_point start) {
                return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            };
            const auto cold_start = Clock::now();
            cold = cap.CaptureHudRoi(nullptr, 0.26f, 0.66f, hd2::CaptureBackend::WgcHdr);
            cold_wall_ms = elapsed(cold_start);
            next = cap.CaptureHudRoi(nullptr, 0.26f, 0.66f, hd2::CaptureBackend::WgcHdr);
            cap.ReleaseCaptureSession();
            const auto prepare_start = Clock::now();
            prepared = cap.PrepareHudCapture(nullptr, 0.26f, 0.66f);
            prepare_ms = elapsed(prepare_start);
            const auto warm_start = Clock::now();
            warm = cap.CaptureHudRoi(nullptr, 0.26f, 0.66f, hd2::CaptureBackend::WgcHdr);
            warm_wall_ms = elapsed(warm_start);
            cap.ReleaseCaptureSession();
            session_released = !cap.HasWgcSession();
            const auto probe = cap.CaptureGdiRegion(nullptr, {5, 8, 32, 24, cold.full_width, cold.full_height});
            region_ok = !probe.Empty() && probe.width == 32 && probe.height == 24;
            bad_region_rejected = cap.CaptureGdiRegion(nullptr, {-1, 0, 32, 24}).Empty() &&
                                  cap.CaptureGdiRegion(nullptr, {0, 0, 32, 24, 1, 1}).Empty();
            cap.ReleaseGdiCache();
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    });
    worker.join();
    std::cout << "  Live WGC HDR probe: ok1=" << cold.ok << " ok2=" << next.ok
              << " used_hdr=" << cold.used_hdr << " ms1=" << cold.elapsed_ms << "ms ms2=" << next.elapsed_ms
              << "ms" << (cold.error.empty() ? "" : (" note=" + cold.error)) << "\n";
    CHECK(cold.ok && !cold.image.Empty() && next.ok && !next.image.Empty(),
          "FastScreenCapturer WgcHdr captures two consecutive frames cleanly (with GDI fallback on SDR)");
    std::cout << "  Cold capture: wall=" << cold_wall_ms << "ms setup=" << cold.setup_ms << "ms reported=" << cold.elapsed_ms
              << "ms; prepared=" << prepared << " in " << prepare_ms << "ms; warm capture: used_hdr=" << warm.used_hdr
              << " wall=" << warm_wall_ms << "ms setup=" << warm.setup_ms << "ms reported=" << warm.elapsed_ms << "ms\n";
    CHECK(cold.elapsed_ms >= cold.setup_ms && cold.elapsed_ms <= cold_wall_ms &&
          warm.elapsed_ms >= warm.setup_ms && warm.elapsed_ms <= warm_wall_ms,
          "HUD capture elapsed time includes setup and stays within the caller's measured time");
    CHECK(warm.ok && !warm.image.Empty() && warm.image.width == cold.image.width &&
          warm.image.height == cold.image.height && session_released,
          "Prepared capture preserves ROI sizing and session teardown");
    CHECK(region_ok && bad_region_rejected, "GDI accepts small offset regions and rejects invalid or resized regions");
}

void TestWheelSyncStateLogic() {
    std::cout << "--- TestWheelSyncStateLogic ---\n";

    auto make_item = [](const std::string& id, const std::string& code,
                        hd2::StratagemColor color, bool on_cd) {
        hd2::WheelItem it{};
        it.stratagem_id = id;
        it.code = hd2::StringToCode(code);
        it.color = color;
        it.on_cooldown = on_cd;
        it.db_verified = true;
        return it;
    };

    const std::vector<hd2::WheelItem> empty_items;
    const std::vector<hd2::WheelItem> base_pinned = {
        make_item("reinforce", "UDRLU", hd2::StratagemColor::Yellow, false),
        make_item("b_1_supply_pack", "DLDUUD", hd2::StratagemColor::Blue, false),
        make_item("a_mg_43_machine_gun_sentry", "DURRU", hd2::StratagemColor::Green, true),
    };
    const std::vector<hd2::WheelItem> cd_ready_same_layout = {
        make_item("reinforce", "UDRLU", hd2::StratagemColor::Yellow, false),
        make_item("b_1_supply_pack", "DLDUUD", hd2::StratagemColor::Blue, false),
        make_item("a_mg_43_machine_gun_sentry", "DURRU", hd2::StratagemColor::Green, false),
    };
    const std::vector<hd2::WheelItem> added_hellbomb = {
        make_item("reinforce", "UDRLU", hd2::StratagemColor::Yellow, false),
        make_item("b_1_supply_pack", "DLDUUD", hd2::StratagemColor::Blue, false),
        make_item("a_mg_43_machine_gun_sentry", "DURRU", hd2::StratagemColor::Green, true),
        make_item("hellbomb", "DULDURDU", hd2::StratagemColor::Yellow, false),
    };
    const std::vector<hd2::WheelItem> swapped_loadout = {
        make_item("reinforce", "UDRLU", hd2::StratagemColor::Yellow, false),
        make_item("b_1_supply_pack", "DLDUUD", hd2::StratagemColor::Blue, false),
        make_item("di_2_shield_piercer", "DLRUD", hd2::StratagemColor::Blue, false),
    };

    using Policy = hd2::HudCachePolicy;
    using State = hd2::WheelSyncState;
    const auto& pack = base_pinned[1];
    hd2::HudCacheVerification verification;
    hd2::HudScanResponse live{};
    live.cap_ok = true;
    live.rec.ok = true;
    live.rec.items = {pack};
    live.capture_start_tick = 1000;
    live.wheel_session_id = 7;
    verification.Observe(live);
    CHECK(verification.VerifiedFor(7) && !verification.VerifiedFor(8),
          "A ready HUD scan verifies only its own wheel opening");
    hd2::HudScanResponse empty_scan{};
    verification.Observe(empty_scan);
    empty_scan.cancelled = true;
    verification.Observe(empty_scan);
    CHECK(verification.captured_tick == 1000, "A cancelled scan does not count as a second miss");
    empty_scan.cancelled = false;
    verification.Observe(empty_scan);
    CHECK(!verification.VerifiedFor(7) && !verification.captured_tick,
          "Two empty background or late results invalidate the recent preview");
    live.wheel_session_id = 0;
    verification.Observe(live);
    CHECK(verification.captured_tick == 1000 && !verification.VerifiedFor(0) && !verification.VerifiedFor(7),
          "A background scan can restore the preview but cannot verify an open wheel");
    live.rec.wipe_in_progress_detected = true;
    verification.Observe(live);
    CHECK(!verification.captured_tick && !live.HasCallableItems(),
          "A partial Disruptor wipe invalidates cached codes even if some rows are readable");
    CHECK(hd2::CanCommitWheelItem(Policy::Smart, State::Scanning, pack, base_pinned, 1000, 1500, false),
          "Smart permits a quick flick with a recently verified preview");
    CHECK(!hd2::CanCommitWheelItem(Policy::Smart, State::Scanning, pack, base_pinned, 1000, 16000, false) &&
          !hd2::CanCommitWheelItem(Policy::Smart, State::Scanning, pack, base_pinned, 0, 1500, false),
          "Smart rejects stale or invalidated previews");
    CHECK(!hd2::CanCommitWheelItem(Policy::Smart, State::Unverified, pack, base_pinned, 1000, 1500, false) &&
          hd2::CanCommitWheelItem(Policy::Fast, State::Unverified, pack, base_pinned, 1000, 1500, false),
          "Repeated empty scans block stale input unless explicitly configured for fast cache");
    CHECK(!hd2::CanCommitWheelItem(Policy::Strict, State::Scanning, pack, base_pinned, 1000, 1500, false) &&
          hd2::CanCommitWheelItem(Policy::Strict, State::Synced, pack, base_pinned, 1000, 1500, true) &&
          hd2::CanCommitWheelItem(Policy::Strict, State::StaticReady, pack, empty_items, 0, 1500, false),
          "Strict waits for live scans and leaves the 4+6 wheel usable");
    CHECK(!hd2::CanCommitWheelItem(Policy::Strict, State::UpdatePending, pack, base_pinned, 1000, 1500, false) &&
          !hd2::CanCommitWheelItem(Policy::Strict, State::Synced, pack, base_pinned, 1000, 1500, false) &&
          hd2::CanCommitWheelItem(Policy::Strict, State::UpdatePending, pack, base_pinned, 1000, 1500, true),
          "Strict requires a ready scan from this wheel even if the cooldown pass changes the layout");
    CHECK(!hd2::CanCommitWheelItem(Policy::Fast, State::Unverified, base_pinned.back(), base_pinned, 1000, 1500, false),
          "Fast cache does not bypass cooldowns");
    CHECK(hd2::CanCommitWheelItem(Policy::Smart, State::UpdatePending, pack, swapped_loadout, 1000, 1500, true) &&
          !hd2::CanCommitWheelItem(Policy::Smart, State::UpdatePending, added_hellbomb.back(), swapped_loadout, 1000, 1500, true),
          "A changed layout preserves a matching selection and blocks disappeared mission items");
    auto changed = pack;
    changed.code = hd2::StringToCode("UDRL");
    CHECK(!hd2::CanCommitWheelItem(Policy::Smart, State::Scanning, pack, {changed}, 1000, 1500, false) &&
          !hd2::CanCommitWheelItem(Policy::Smart, State::UpdatePending, pack, {changed}, 1000, 1500, true),
          "A late scan with a rotated code invalidates both cached and pending selections");
    auto reinforce = base_pinned.front();
    reinforce.on_cooldown = true;
    CHECK(hd2::CanCommitWheelItem(Policy::Smart, State::Scanning, reinforce, {reinforce}, 1000, 1500, false),
          "Reinforce keeps the normal cooldown exemption in the verified preview");
    reinforce.scrambled_live = true;
    CHECK(!hd2::CanCommitWheelItem(Policy::Fast, State::Scanning, reinforce, {reinforce}, 1000, 1500, false),
          "A missing scrambled Reinforce code stays blocked");

    CHECK(!hd2::HasSameSectorLayout(empty_items, empty_items),
          "HasSameSectorLayout returns false for empty wheels");
    CHECK(hd2::HasSameSectorLayout(base_pinned, cd_ready_same_layout),
          "HasSameSectorLayout returns true when only on_cooldown flags change");
    CHECK(!hd2::HasSameSectorLayout(base_pinned, added_hellbomb),
          "HasSameSectorLayout returns false when a contextual mission stratagem is added");
    CHECK(!hd2::HasSameSectorLayout(base_pinned, swapped_loadout),
          "HasSameSectorLayout returns false when a slot changes to a different stratagem");

    auto aiming = base_pinned;
    auto new_layout = cd_ready_same_layout;
    new_layout.insert(new_layout.begin(), added_hellbomb.back());
    new_layout[2].on_cooldown = true;
    hd2::RefreshPendingPinnedCooldowns(aiming, new_layout);
    CHECK(hd2::HasSameSectorLayout(aiming, base_pinned) && aiming[1].on_cooldown && !aiming[2].on_cooldown &&
          hd2::CanCommitWheelItem(Policy::Smart, State::UpdatePending, aiming[2], new_layout, 1000, 1500, true),
          "Live cooldowns follow matching pins while a new layout waits for the cursor to center");
    auto scrambled = pack;
    scrambled.scrambled_live = true;
    hd2::RefreshPendingPinnedCooldowns(aiming, {changed, scrambled});
    CHECK(aiming[1].on_cooldown, "Changed or scrambled arrows cannot unlock a pending pin");

    CHECK(!hd2::DidWheelItemsChange(base_pinned, base_pinned),
          "DidWheelItemsChange is false for identical wheel items");
    CHECK(hd2::DidWheelItemsChange(base_pinned, cd_ready_same_layout),
          "DidWheelItemsChange detects cooldown recovery");
    CHECK(hd2::DidWheelItemsChange(base_pinned, added_hellbomb),
          "DidWheelItemsChange detects added stratagem");

    CHECK(hd2::EvaluateWheelLiveSyncDecision(false, false, false, false, false) ==
              hd2::WheelLiveSyncDecision::ApplyAndSync,
          "Sync decision applies immediately when user is centered in deadzone");
    CHECK(hd2::EvaluateWheelLiveSyncDecision(true, false, false, true, false) ==
              hd2::WheelLiveSyncDecision::ApplyInPlaceAndSync,
          "Sync decision refreshes cooldowns in-place while aiming when sector layout is unchanged");
    CHECK(hd2::EvaluateWheelLiveSyncDecision(true, false, false, false, false) ==
              hd2::WheelLiveSyncDecision::DeferUntilDeadzone,
          "Sync decision defers layout change while user is aiming to prevent mid-flick misfires");
    CHECK(hd2::EvaluateWheelLiveSyncDecision(true, false, true, false, false) ==
              hd2::WheelLiveSyncDecision::ApplyAndSync,
          "Sync decision immediately replaces wheel when entering Cognitive Disruptor range");
    CHECK(hd2::EvaluateWheelLiveSyncDecision(true, true, false, false, false) ==
              hd2::WheelLiveSyncDecision::ApplyAndSync,
          "Sync decision immediately replaces wheel when leaving Cognitive Disruptor range");
    CHECK(hd2::EvaluateWheelLiveSyncDecision(true, true, true, false, true) ==
              hd2::WheelLiveSyncDecision::ApplyAndSync,
          "Sync decision immediately replaces wheel when Cognitive Disruptor codes rotate");
}

void TestAutoEquipDebugQueue() {
    std::cout << "--- TestAutoEquipDebugQueue ---\n";
    std::promise<void> started, release;
    auto resume = release.get_future();
    const auto caller = std::this_thread::get_id();
    bool background = false;
    int completed = 0;
    hd2::HudScanService service;
    service.Start({});
    service.EnqueueAutoEquipCapture([&](hd2::FastScreenCapturer&) {
        background = std::this_thread::get_id() != caller;
        started.set_value();
        if (resume.wait_for(std::chrono::seconds(3)) == std::future_status::ready) ++completed;
    });
    CHECK(started.get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready,
          "An F9 diagnostic job starts independently of the caller");
    service.EnqueueAutoEquipCapture([&](hd2::FastScreenCapturer&) { ++completed; });
    release.set_value();
    service.Stop();
    CHECK(background && completed == 2, "A slow save does not hold up F9 and shutdown drains both queued captures");
}

void TestWheelFollowupPreview(const std::filesystem::path& repo, const hd2::StratagemDatabase& db) {
    std::cout << "--- TestWheelFollowupPreview ---\n";
    using Preview = hd2::HudFollowupPreview;
    using Policy = hd2::HudCachePolicy;
    using State = hd2::WheelSyncState;
    hd2::WheelItem pack{};
    pack.stratagem_id = "b_1_supply_pack";
    pack.code = hd2::StringToCode("DLDUUD");
    pack.color = hd2::StratagemColor::Blue;
    pack.db_verified = true;
    auto piercer = pack;
    piercer.stratagem_id = "di_2_shield_piercer";
    piercer.code = hd2::StringToCode("DULRDU");

    hd2::HudScanResponse drop{};
    drop.from_wheel_open = true;
    drop.attempt_num = 2;
    hd2::WheelItem fragment{};
    fragment.unknown_new = true;
    fragment.code = hd2::StringToCode("UDDUU");
    drop.rec.items = {fragment};
    CHECK(drop.DeferWheelDrop(false) && drop.DeferWheelDrop(true),
          "A second-frame unknown flyby tail cannot replace the cache before or after release");
    drop.rec.items = {piercer};
    CHECK(!drop.DeferWheelDrop(true) && drop.DeferWheelDrop(false),
          "Only a still-open wheel can confirm a sharp drop on its second pass");
    drop.attempt_num = 3;
    drop.rec.items = {fragment};
    CHECK(!drop.DeferWheelDrop(true) && drop.DeferWheelDrop(false),
          "A persistent unknown remains usable after rescan, late drops are still ignored");

    CHECK(Preview::IsImmediateReopen(3, 10000, 4, 10522) && Preview::IsImmediateReopen(23, 10000, 24, 10615),
          "Reopen immediately after sending either support stratagem");
    CHECK(!Preview::IsImmediateReopen(3, 10000, 5, 10522) && !Preview::IsImmediateReopen(0, 10000, 1, 10522) &&
          !Preview::IsImmediateReopen(3, 10000, 4, 12000) && !Preview::IsImmediateReopen(3, 10000, 4, 9900),
          "Skip older wheels, direct hotkeys and calls outside the reopen window");

    hd2::HudScanResponse ready{};
    ready.cap_ok = ready.rec.ok = true;
    ready.rec.items = {pack, piercer};
    ready.wheel_session_id = 3;
    ready.capture_start_tick = 9000;
    hd2::HudCacheVerification cache{};
    cache.Observe(ready);
    auto latest = std::move(ready.rec.items);
    CHECK(cache.VerifiedFor(3) && hd2::CanCommitWheelItem(Policy::Strict, State::Synced, pack, latest,
          cache.captured_tick, 9500, cache.VerifiedFor(3)), "Unpinned HUD items stay verified after moving to the cache");

    Preview preview{cache.captured_tick};
    hd2::HudScanResponse empty{};
    empty.from_wheel_open = true;
    empty.wheel_session_id = 4;
    empty.cap_ok = true;
    empty.attempt_num = 1;
    cache.Observe(empty);
    CHECK(!preview.RetryWhileOpening(empty, 152), "First miss keeps the normal fast retry");
    empty.attempt_num = 2;
    cache.Observe(empty);
    CHECK(!cache.captured_tick && preview.RetryWhileOpening(empty, 233) &&
          !preview.CanUseFor(pack, piercer.stratagem_id, 250),
          "Two empty frames trigger an earlier rescan but cannot authorize a cached call on their own");
    CHECK(preview.CanUseFor(pack, piercer.stratagem_id, 250, true),
          "Waiting for a live target is allowed even if phase 2 has not returned yet");

    hd2::HudCooldownObservation startup{};
    startup.kind = hd2::HudRowTimerKind::InboundOrActive;
    preview.ObserveStatus({startup}, piercer.stratagem_id);
    empty.attempt_num = 3;
    CHECK(preview.RetryWhileOpening(empty, 365) && preview.CanUseFor(pack, piercer.stratagem_id, 437) &&
          hd2::CanCommitWheelItem(Policy::Smart, State::Scanning, pack, latest, preview.verified_tick, 10959, false),
          "Piercer activating with a partly obscured icon permits the pack at 437 ms");
    startup.matched_stratagem_id = pack.stratagem_id;
    preview.ObserveStatus({startup}, pack.stratagem_id);
    CHECK(preview.CanUseFor(piercer, pack.stratagem_id, 609) &&
          hd2::CanCommitWheelItem(Policy::Smart, State::Scanning, piercer, latest, preview.verified_tick, 11224, false),
          "Pack activating permits the piercer at 609 ms");
    auto mission = piercer;
    mission.color = hd2::StratagemColor::Yellow;
    mission.stratagem_id = "hellbomb";
    CHECK(!preview.CanUseFor(pack, pack.stratagem_id, 437) && !preview.CanUseFor(mission, pack.stratagem_id, 437) &&
          !preview.CanUseFor(piercer, pack.stratagem_id, Preview::kSettleMs),
          "Follow-up excludes the previous target, contextual codes and late releases");
    latest.back().on_cooldown = true;
    CHECK(!hd2::CanCommitWheelItem(Policy::Smart, State::Scanning, piercer, latest, preview.verified_tick, 11224, false) &&
          !hd2::CanCommitWheelItem(Policy::Strict, State::Scanning, pack, latest, preview.verified_tick, 11224, false) &&
          !hd2::CanCommitWheelItem(Policy::Smart, State::Scanning, pack, latest, preview.verified_tick, 24000, false),
          "A follow-up still obeys live cooldowns, strict mode and the original 15 s verification limit");
    preview.ObserveStatus({startup}, piercer.stratagem_id);
    CHECK(!preview.CanUseFor(pack, piercer.stratagem_id, 437), "A different activation cannot authorize a follow-up");
    hd2::HudCooldownObservation noise{};
    noise.kind = hd2::HudRowTimerKind::InboundOrActive;
    startup.seconds_remaining = 14;
    preview.ObserveStatus({noise, startup, noise, noise}, pack.stratagem_id);
    CHECK(preview.CanUseFor(piercer, pack.stratagem_id, 300),
          "A matched inbound pack survives three untimed grid artifacts on a quick release");
    preview.ObserveStatus({noise, noise}, pack.stratagem_id);
    CHECK(!preview.activating, "Multiple unidentified rows cannot confirm startup");
    auto conflict = noise;
    conflict.matched_stratagem_id = piercer.stratagem_id;
    preview.ObserveStatus({startup, conflict}, pack.stratagem_id);
    CHECK(!preview.activating, "A second identified activation rejects the partial-menu hint");
    conflict.kind = hd2::HudRowTimerKind::AirDefenseBlocked;
    preview.ObserveStatus({startup, conflict}, pack.stratagem_id);
    CHECK(!preview.activating, "Air defense blocks the activation hint");
    noise.seconds_remaining = 9;
    preview.ObserveStatus({startup, noise}, pack.stratagem_id);
    CHECK(!preview.activating, "An unidentified timer is not an empty grid slot");
    preview.ObserveStatus({startup}, pack.stratagem_id);
    empty.rec.red_header_detected = true;
    CHECK(!preview.RetryWhileOpening(empty, 360) && !preview.CanUseFor(piercer, pack.stratagem_id, 437),
          "A red HUD warning discards the follow-up immediately");

    using Pending = hd2::PendingHudSelection;
    using Decision = Pending::Decision;
    Pending pending{4, 10219, Pending::Deadline(10000, 10219, 125), nullptr, piercer};
    CHECK(pending.deadline == 10450 && Pending::Deadline(10000, 10609, 125) == 10759 &&
          Pending::Deadline(10000, 10141, 500) == 10650, "Allow a final scan for slow HUD settings and late releases");
    CHECK(pending.Check(empty, 10240) == Decision::Reject, "Red warnings invalidate a released selection");
    empty.rec.red_header_detected = false;
    CHECK(pending.Check(empty, 10240) == Decision::Retry && pending.Check(empty, 10450) == Decision::Reject,
          "219 ms release cannot send through an empty menu, even after the old 210 ms gate");
    ready.from_wheel_open = true;
    ready.rec.items = {piercer};
    CHECK(pending.Check(ready, 10350) == Decision::Ignore, "An older wheel cannot fire a new pending selection");
    ready.wheel_session_id = 4;
    CHECK(pending.Check(ready, 10350) == Decision::Confirm && pending.Check(ready, 10451) == Decision::Reject,
          "Exact target on a third scan confirms once within the deadline, independent of sector index");
    ready.rec.items.front().fuzzy_repaired = true;
    CHECK(pending.Check(ready, 10350) == Decision::Retry, "A repaired direction is insufficient for early release");
    ready.rec.items = {pack};
    CHECK(pending.Check(ready, 10350) == Decision::Reject, "Another ready item cannot replace the selection");
    ready.rec.items = {piercer};
    ready.rec.items.front().on_cooldown = true;
    CHECK(pending.Check(ready, 10350) == Decision::Reject, "New cooldown blocks sending");
    ready.rec.items = {piercer};
    ready.rec.items.front().code.pop_back();
    CHECK(pending.Check(ready, 10350) == Decision::Reject, "Incomplete direction codes are rejected");
    ready.rec.items = {piercer};
    ready.rec.disruptor_detected = true;
    CHECK(pending.Check(ready, 10350) == Decision::Reject, "A newly detected disruptor cancels the normal code");
    pending = {};
    CHECK(pending.Check(ready, 10350) == Decision::Ignore, "A cancelled selection ignores late completions");

    // Optional real 4K captures from the failed 219 ms attempt and the next menu opening.
    const auto dir = repo / L"build" / L"debug_captures";
    hd2::FastScreenCapturer cap;
    hd2::HudStratagemRecognizer recognizer;
    auto replay = [&](const wchar_t* file, Decision expected) {
        if (!std::filesystem::exists(dir / file)) return;
        hd2::BgraImage image;
        std::string err;
        hd2::HudScanResponse scan{};
        scan.from_wheel_open = true;
        scan.wheel_session_id = pending.session;
        scan.cap_ok = cap.LoadPng(dir / file, image, err);
        if (scan.cap_ok) scan.rec = recognizer.Recognize(image, 3840, 2160, db, false);
        CHECK(scan.cap_ok && pending.Check(scan, pending.selected_tick + 30) == expected,
              "Real HUD replay distinguishes activation, a full code, and cooldown");
    };
    pending = {2, 10219, 10450, nullptr, piercer};
    replay(L"hud_20261231_173723_196_wgc_hdr_items0_blobs0.png", Decision::Retry);
    replay(L"hud_20261231_173723_315_wgc_hdr_items0_blobs0.png", Decision::Retry);
    pending = {3, 11140, 11450, nullptr, piercer};
    replay(L"hud_20261231_173724_779_wgc_hdr_items7_blobs37.png", Decision::Confirm);
    pending = {4, 12140, 12450, nullptr, piercer};
    replay(L"hud_20261231_173736_273_wgc_hdr_items6_blobs31.png", Decision::Reject);
}

void TestHudSettleScheduleAndDefaults() {
    std::cout << "--- TestHudSettleScheduleAndDefaults ---\n";
    const hd2::AppConfig def = hd2::DefaultConfig();
    CHECK(def.hud_settle_delay_ms == 130, "Default hud_settle_delay_ms is 130ms");

    // 1. Normal wheel open: dispatch immediately to worker with exact 130ms pre-wait (zero 16ms WM_TIMER jitter).
    const auto d_normal = hd2::EvaluateHudScanDispatchSchedule(
        /*from_wheel_open=*/true, /*hud_scan_attempts=*/0, /*last_capture_from_wheel=*/true,
        /*desired_wait_ms=*/130, /*has_last_capture=*/true, /*since_last_capture_ms=*/2000,
        /*min_capture_gap_ms=*/260, /*overlaps_hud_roi=*/false);
    CHECK(d_normal.dispatch_now && d_normal.wait_ms == 130,
          "Normal wheel open dispatches immediately with 130ms high-res worker wait");

    // 2. First wheel open right after a background HUD poll is exempt from 260ms gap.
    const auto d_exempt = hd2::EvaluateHudScanDispatchSchedule(
        true, 0, false, 130, true, 40, 260, false);
    CHECK(d_exempt.dispatch_now && d_exempt.wait_ms == 130,
          "First wheel open after background poll stays at 130ms (exempt from poll gap)");

    // 3. Rapid wheel-to-wheel reopen respects 260ms BitBlt/capture cooldown, still via worker pre-wait.
    const auto d_rapid = hd2::EvaluateHudScanDispatchSchedule(
        true, 0, true, 130, true, 80, 260, false);
    CHECK(d_rapid.dispatch_now && d_rapid.wait_ms == 180,
          "Rapid wheel reopen enforces remaining 180ms cooldown via worker pre-wait");

    // 4. Narrow-screen overlap defers hiding wheel until settle deadline actually reaches 0ms.
    const auto d_overlap_early = hd2::EvaluateHudScanDispatchSchedule(
        true, 0, true, 130, false, 0, 260, true);
    CHECK(!d_overlap_early.dispatch_now && d_overlap_early.wait_ms == 130,
          "Overlapping narrow-screen wheel waits on main timer so wheel stays visible during settle");
    const auto d_overlap_due = hd2::EvaluateHudScanDispatchSchedule(
        true, 0, true, 0, false, 0, 260, true);
    CHECK(d_overlap_due.dispatch_now && d_overlap_due.wait_ms == 0,
          "Overlapping narrow-screen wheel proceeds once settle deadline arrives");

    // 5. Long Unverified jammer recovery poll (600ms > 550ms) stays on main timer without tying up worker.
    const auto d_long = hd2::EvaluateHudScanDispatchSchedule(
        true, 3, true, 600, true, 100, 260, false);
    CHECK(!d_long.dispatch_now && d_long.wait_ms == 600,
          "Long 600ms jammer recovery poll stays on main timer");

    // 6. Background HUD poll respects cooldown and never pre-waits.
    const auto d_bg_cool = hd2::EvaluateHudScanDispatchSchedule(
        false, 0, false, 0, true, 100, 260, false);
    CHECK(!d_bg_cool.dispatch_now && d_bg_cool.wait_ms == 160,
          "Background HUD poll skips dispatch during 260ms cooldown");
    const auto d_bg_ready = hd2::EvaluateHudScanDispatchSchedule(
        false, 0, false, 0, true, 500, 260, false);
    CHECK(d_bg_ready.dispatch_now && d_bg_ready.wait_ms == 0,
          "Background HUD poll dispatches immediately once cooldown elapsed");

    // 7. Fast settle-retry bypasses 260ms gap when allow_fast_retry_bypass is true.
    const auto d_fast_wgc = hd2::EvaluateHudScanDispatchSchedule(
        true, 1, true, 35, true, 10, 260, false, 550, true);
    CHECK(d_fast_wgc.dispatch_now && d_fast_wgc.wait_ms == 35,
          "Fast settle-retry (WGC 35ms) bypasses 260ms gap and dispatches immediately");
    const auto d_fast_gdi = hd2::EvaluateHudScanDispatchSchedule(
        true, 1, true, 55, true, 10, 260, false, 550, true);
    CHECK(d_fast_gdi.dispatch_now && d_fast_gdi.wait_ms == 55,
          "Fast settle-retry (GDI 55ms) bypasses 260ms gap and dispatches immediately");
    const auto d_no_bypass = hd2::EvaluateHudScanDispatchSchedule(
        true, 1, true, 35, true, 10, 260, false, 550, false);
    CHECK(d_no_bypass.dispatch_now && d_no_bypass.wait_ms == 250,
          "Without fast-retry bypass, attempt 2 still enforces 260ms gap");
}

void TestMidSlideHudPreRecognition(const hd2::StratagemDatabase& db) {
    std::cout << "--- TestMidSlideHudPreRecognition ---\n";

    auto draw_canonical_arrow = [](hd2::BgraImage& img, int x0, int y0, int side, hd2::Direction dir) {
        auto up_contains = [](float nx, float ny) -> bool {
            if (ny < 0.0f || ny > 1.0f || nx < 0.0f || nx > 1.0f) return false;
            const float dx = std::fabs(nx - 0.5f);
            if (ny <= 0.62f) return dx <= 0.50f * (ny / 0.62f);
            return dx <= 0.23f;
        };
        for (int py = 0; py < side; ++py) {
            const int iy = y0 + py;
            if (iy < 0 || iy >= img.height) continue;
            for (int px = 0; px < side; ++px) {
                const int ix = x0 + px;
                if (ix < 0 || ix >= img.width) continue;
                const float nx = (static_cast<float>(px) + 0.5f) / static_cast<float>(side);
                const float ny = (static_cast<float>(py) + 0.5f) / static_cast<float>(side);
                bool hit = false;
                switch (dir) {
                    case hd2::Direction::Up:    hit = up_contains(nx, ny); break;
                    case hd2::Direction::Down:  hit = up_contains(1.0f - nx, 1.0f - ny); break;
                    case hd2::Direction::Left:  hit = up_contains(1.0f - ny, nx); break;
                    case hd2::Direction::Right: hit = up_contains(ny, 1.0f - nx); break;
                }
                if (hit) {
                    const size_t o = (static_cast<size_t>(iy) * static_cast<size_t>(img.width) + static_cast<size_t>(ix)) * 4u;
                    img.bgra[o + 0] = 235;
                    img.bgra[o + 1] = 235;
                    img.bgra[o + 2] = 235;
                    img.bgra[o + 3] = 255;
                }
            }
        }
    };

    auto draw_icon_border = [](hd2::BgraImage& img, int first_arrow_x0, int arrow_y0, int side, hd2::StratagemColor color) {
        const int icon_side = static_cast<int>(std::lround(side * 2.82f));
        const int icon_x1 = static_cast<int>(std::lround(first_arrow_x0 - side * 1.62f));
        const int icon_y1 = static_cast<int>(std::lround(arrow_y0 + side + side * 0.14f));
        const int icon_x0 = icon_x1 - icon_side;
        const int icon_y0 = icon_y1 - icon_side;
        uint8_t br = 220, bg = 200, bb = 70;
        if (color == hd2::StratagemColor::Red) { br = 220; bg = 60; bb = 60; }
        else if (color == hd2::StratagemColor::Blue) { br = 70; bg = 185; bb = 235; }
        else if (color == hd2::StratagemColor::Green) { br = 90; bg = 205; bb = 80; }
        for (int y = icon_y0; y < icon_y1; ++y) {
            if (y < 0 || y >= img.height) continue;
            for (int x = icon_x0; x < icon_x1; ++x) {
                if (x < 0 || x >= img.width) continue;
                const bool border = (x < icon_x0 + 3 || x >= icon_x1 - 3 || y < icon_y0 + 3 || y >= icon_y1 - 3);
                if (!border) continue;
                const size_t o = (static_cast<size_t>(y) * static_cast<size_t>(img.width) + static_cast<size_t>(x)) * 4u;
                img.bgra[o + 0] = bb;
                img.bgra[o + 1] = bg;
                img.bgra[o + 2] = br;
                img.bgra[o + 3] = 255;
            }
        }
    };

    struct SynthRow {
        int first_arrow_x0;
        int arrow_y0;
        const char* code;
        hd2::StratagemColor color;
    };

    auto make_synth_roi = [&](const std::vector<SynthRow>& rows) -> hd2::BgraImage {
        hd2::BgraImage img{};
        img.width = 500;
        img.height = 712;
        img.bgra.resize(static_cast<size_t>(img.width) * static_cast<size_t>(img.height) * 4u);
        for (size_t i = 0; i < img.bgra.size(); i += 4u) {
            img.bgra[i + 0] = 28;
            img.bgra[i + 1] = 28;
            img.bgra[i + 2] = 28;
            img.bgra[i + 3] = 255;
        }
        const int side = 15;
        const int pitch_x = 22;
        for (const auto& r : rows) {
            draw_icon_border(img, r.first_arrow_x0, r.arrow_y0, side, r.color);
            const auto dirs = hd2::StringToCode(r.code);
            for (size_t k = 0; k < dirs.size(); ++k) {
                draw_canonical_arrow(img, r.first_arrow_x0 + static_cast<int>(k) * pitch_x, r.arrow_y0, side, dirs[k]);
            }
        }
        return img;
    };

    hd2::HudStratagemRecognizer rec;

    // 1. Late mid-slide: first_arrow_x0=56px (left of scan_x0=76px), icon clipped at x0 < 0.
    {
        const auto roi = make_synth_roi({
            {56, 120, "DDUR",   hd2::StratagemColor::Yellow},
            {56, 170, "DULRDU", hd2::StratagemColor::Blue},
            {56, 220, "DLDUUD", hd2::StratagemColor::Blue},
            {56, 270, "DURDUU", hd2::StratagemColor::Green},
        });
        const auto res = rec.Recognize(roi, 1920, 1080, db);
        CHECK(res.ok && res.items.size() == 4, "Late mid-slide recognizes all 4 stratagems intact");
        CHECK(res.pre_recognized_mid_slide, "Late mid-slide sets pre_recognized_mid_slide=true");
        CHECK(!res.auto_disruptor_detected && !res.disruptor_detected,
              "Late mid-slide never false-triggers Cognitive Disruptor");
        if (res.items.size() == 4) {
            CHECK(res.items[0].stratagem_id == "resupply" &&
                      res.items[1].stratagem_id == "di_2_shield_piercer" &&
                      res.items[2].stratagem_id == "b_1_supply_pack" &&
                      res.items[3].stratagem_id == "a_flam_40_flame_sentry",
                  "Late mid-slide recovers exact stratagem IDs including Arrow #0");
            CHECK(res.items[0].icon.Empty() && res.items[1].icon.Empty() &&
                      res.items[2].icon.Empty() && res.items[3].icon.Empty(),
                  "Late mid-slide skips clipped icons (icon.Empty() == true)");
        }
    }

    // 2. Early mid-slide: Arrow #0 clipped near/off left screen edge (first_arrow_x0=6px).
    {
        const auto roi = make_synth_roi({
            {6, 120, "DDUR",   hd2::StratagemColor::Yellow},
            {6, 170, "DULRDU", hd2::StratagemColor::Blue},
            {6, 220, "DLDUUD", hd2::StratagemColor::Blue},
            {6, 270, "DURDUU", hd2::StratagemColor::Green},
        });
        const auto res = rec.Recognize(roi, 1920, 1080, db);
        CHECK(!res.ok && res.items.empty(), "Early mid-slide (Arrow #0 near left edge) is rejected");
        CHECK(res.hud_sliding_in, "Early mid-slide sets hud_sliding_in=true for fast settle retry");
        CHECK(!res.auto_disruptor_detected && !res.disruptor_detected,
              "Early mid-slide never false-triggers Cognitive Disruptor");
    }

    // 3. Staggered row slide: Reinforce settled at 119px, Resupply mid-slide at 113px (6px delta).
    {
        const auto roi = make_synth_roi({
            {119, 120, "UDRLU", hd2::StratagemColor::Yellow},
            {113, 170, "DDUR",  hd2::StratagemColor::Yellow},
        });
        const auto res = rec.Recognize(roi, 1920, 1080, db);
        CHECK(res.ok && res.items.size() == 2,
              "Staggered row slide recognizes both settled and sliding rows");
        if (res.items.size() == 2) {
            CHECK(res.items[0].stratagem_id == "reinforce" &&
                      res.items[1].stratagem_id == "resupply",
                  "Staggered row slide recovers exact IDs for Reinforce and Resupply");
        }
    }

    // 4. Mid-slide with unknown/scrambled codes: rejected as sliding, never false-triggers Disruptor.
    {
        const auto roi = make_synth_roi({
            {56, 120, "RLRRLU", hd2::StratagemColor::Yellow},
            {56, 170, "LLRLUD", hd2::StratagemColor::Blue},
            {56, 220, "RRLLDU", hd2::StratagemColor::Green},
        });
        const auto res = rec.Recognize(roi, 1920, 1080, db);
        CHECK(!res.ok && res.items.empty(), "Mid-slide with unknown codes is rejected cleanly");
        CHECK(res.hud_sliding_in, "Mid-slide with unknown codes sets hud_sliding_in=true");
        CHECK(!res.auto_disruptor_detected && !res.disruptor_detected,
              "Mid-slide with unknown codes never false-triggers Cognitive Disruptor");
    }
}

void TestLoadoutShareCode(const hd2::StratagemDatabase& db) {
    std::cout << "--- TestLoadoutShareCode ---\n";

    // 1. Canonical HD2L1 round-trip with UTF-8 Chinese name + 4 slots
    {
        hd2::LoadoutPreset src{};
        src.id = "lp_bot";
        src.name = "机器人反重甲";
        src.slots = {
            "eagle_500kg_bomb",
            "orbital_laser",
            "gr_8_recoilless_rifle",
            "a_mls_4x_rocket_sentry",
        };
        const std::string code = hd2::EncodeLoadoutShareCode(src);
        CHECK(code.rfind("HD2L1:", 0) == 0, "EncodeLoadoutShareCode starts with HD2L1:");
        CHECK(code.size() < 220u, "Encoded share code stays compact");

        const auto dec = hd2::DecodeLoadoutShareCode(code, &db);
        CHECK(dec.ok, "DecodeLoadoutShareCode decodes canonical code cleanly");
        CHECK(dec.name == src.name, "DecodeLoadoutShareCode preserves UTF-8 preset name");
        CHECK(dec.valid_slot_count == 4, "DecodeLoadoutShareCode keeps all 4 valid slots");
        CHECK(dec.slots == src.slots, "DecodeLoadoutShareCode round-trips exact slot order");
        CHECK(dec.skipped_unknown == 0 && dec.skipped_mission == 0 && dec.skipped_duplicate == 0,
              "Clean share code has zero skipped items");

        // 2. Embedded inside noisy chat text (QQ / Discord / WeChat copy-paste)
        const std::string noisy = "兄弟们这套打机器人超好用！分享码：「" + code + "」快来试试";
        const auto dec_noisy = hd2::DecodeLoadoutShareCode(noisy, &db);
        CHECK(dec_noisy.ok && dec_noisy.slots == src.slots && dec_noisy.name == src.name,
              "DecodeLoadoutShareCode extracts HD2L1 token cleanly from noisy chat text");
    }

    // 3. Partial slots with middle gap preserves exact slot indices
    {
        hd2::LoadoutPreset partial{};
        partial.name = "Partial Bot";
        partial.slots = {"eagle_500kg_bomb", "", "b_1_supply_pack", ""};
        const std::string code = hd2::EncodeLoadoutShareCode(partial);
        const auto dec = hd2::DecodeLoadoutShareCode(code, &db);
        CHECK(dec.ok && dec.valid_slot_count == 2 &&
                  dec.slots[0] == "eagle_500kg_bomb" && dec.slots[1].empty() &&
                  dec.slots[2] == "b_1_supply_pack" && dec.slots[3].empty(),
              "Partial loadout preserves exact slot indices across round-trip");
    }

    // 4. Plain CSV fallback + mission/unknown/duplicate filtering
    {
        const auto dec = hd2::DecodeLoadoutShareCode(
            "HD2L:eagle_500kg_bomb, reinforce, eagle_500kg_bomb, fake_missing_id | Bot Test", &db);
        CHECK(dec.ok, "Plain HD2L: CSV fallback decodes valid slot");
        CHECK(dec.name == "Bot Test", "Plain HD2L: CSV parses optional |Name suffix");
        CHECK(dec.valid_slot_count == 1 && dec.slots[0] == "eagle_500kg_bomb",
              "Plain CSV keeps only valid equippable non-duplicate slot");
        CHECK(dec.skipped_mission == 1, "Mission/Yellow stratagem (reinforce) is filtered out");
        CHECK(dec.skipped_duplicate == 1, "Duplicate stratagem ID is filtered out");
        CHECK(dec.skipped_unknown == 1, "Unknown stratagem ID is filtered out");
    }

    // 5. Reject empty, invalid prefix, malformed base64, oversized, and mission-only inputs
    CHECK(!hd2::DecodeLoadoutShareCode("", &db).ok, "Empty share code rejected");
    CHECK(!hd2::DecodeLoadoutShareCode("not_a_share_code", &db).ok, "Missing prefix rejected");
    CHECK(!hd2::DecodeLoadoutShareCode("HD2L1:!!!invalid!!!", &db).ok, "Malformed base64 rejected");
    CHECK(!hd2::DecodeLoadoutShareCode("HD2L:reinforce,resupply", &db).ok,
          "Mission-only loadout share code rejected (0 valid equippable slots)");
    CHECK(!hd2::DecodeLoadoutShareCode("HD2L1:" + std::string(2100, 'A'), &db).ok,
          "Oversized share code rejected");

    // 6. Batch share encode & decode (multi-line labeled + empty-preset skipping + concatenated codes)
    {
        hd2::LoadoutPreset p1{};
        p1.id = "lp_1";
        p1.name = "虫族火海";
        p1.slots = {"eagle_500kg_bomb", "orbital_napalm_barrage", "", ""};

        hd2::LoadoutPreset p_empty{};
        p_empty.id = "lp_empty";
        p_empty.name = "空预设";

        hd2::LoadoutPreset p2{};
        p2.id = "lp_2";
        p2.name = "Bot Sniper";
        p2.slots = {"orbital_laser", "b_1_supply_pack", "apw_1_anti_materiel_rifle", ""};

        int skipped_empty = 0;
        const std::string batch_text = hd2::EncodeLoadoutShareCodes({&p1, &p_empty, &p2}, &skipped_empty);
        CHECK(skipped_empty == 1, "EncodeLoadoutShareCodes skips empty presets");
        CHECK(batch_text.find('\n') != std::string::npos, "Multi-preset share output emits one line per preset");

        const auto dec_batch = hd2::DecodeLoadoutShareCodes(batch_text, &db);
        CHECK(dec_batch.ok && dec_batch.items.size() == 2 && dec_batch.skipped_invalid == 0,
              "DecodeLoadoutShareCodes decodes multi-line batch share codes");
        CHECK(dec_batch.items[0].name == p1.name && dec_batch.items[0].slots == p1.slots,
              "Batch decode preserves first preset name and slots");
        CHECK(dec_batch.items[1].name == p2.name && dec_batch.items[1].slots == p2.slots,
              "Batch decode preserves second preset name and slots");

        // Concatenated tokens (no whitespace/newlines) + mixed invalid token
        const std::string concat = hd2::EncodeLoadoutShareCode(p1) + hd2::EncodeLoadoutShareCode(p2) + " HD2L1:!!!bad!!!";
        const auto dec_concat = hd2::DecodeLoadoutShareCodes(concat, &db);
        CHECK(dec_concat.ok && dec_concat.items.size() == 2 && dec_concat.skipped_invalid == 1,
              "DecodeLoadoutShareCodes splits concatenated HD2L1 tokens and counts invalid ones");
    }

    // 7. Batch preset deletion (always keeps at least 1 preset & updates active preset if removed)
    {
        hd2::AppConfig bcfg = hd2::DefaultConfig();
        hd2::EnsureLoadoutPresetsInitialized(bcfg);
        const std::string id0 = bcfg.loadout_presets[0].id;
        const std::string id1 = hd2::CreateLoadoutPreset(bcfg, "Preset B", {"eagle_500kg_bomb", "", "", ""});
        const std::string id2 = hd2::CreateLoadoutPreset(bcfg, "Preset C", {"orbital_laser", "", "", ""});
        CHECK(bcfg.loadout_presets.size() == 3, "Three presets created for batch delete test");
        CHECK(hd2::DeleteLoadoutPresets(bcfg, {id0, id1, id2}) == 0 && bcfg.loadout_presets.size() == 3,
              "DeleteLoadoutPresets refuses to delete all presets");
        CHECK(hd2::DeleteLoadoutPresets(bcfg, {id0, id2, id2}) == 2 && bcfg.loadout_presets.size() == 1,
              "DeleteLoadoutPresets removes deduplicated subset and preserves last remaining preset");
        CHECK(bcfg.active_loadout_preset_id == id1 && bcfg.loadout_presets[0].id == id1,
              "DeleteLoadoutPresets reassigns active preset when active preset was deleted");
    }
}

void TestLoadoutPickerLogic() {
    std::cout << "--- TestLoadoutPickerLogic ---\n";

    // Index wrapping & empty bounds
    CHECK(hd2::LoadoutPickerOverlay::ComputeNextIndex(0, 1, 0) == -1, "ComputeNextIndex handles empty list");
    CHECK(hd2::LoadoutPickerOverlay::ComputeNextIndex(0, -1, 4) == 3, "ComputeNextIndex wraps backward from 0 to N-1");
    CHECK(hd2::LoadoutPickerOverlay::ComputeNextIndex(3, 1, 4) == 0, "ComputeNextIndex wraps forward from N-1 to 0");
    CHECK(hd2::LoadoutPickerOverlay::ComputeNextIndex(1, 1, 4) == 2, "ComputeNextIndex advances cleanly");

    // Independent viewport scroll clamping (wheel scroll never wraps or snaps back to selected index)
    CHECK(hd2::LoadoutPickerOverlay::ClampScrollOffset(-3, 12, 7) == 0,
          "ClampScrollOffset clamps negative scroll to 0");
    CHECK(hd2::LoadoutPickerOverlay::ClampScrollOffset(3, 12, 7) == 3,
          "ClampScrollOffset preserves valid viewport offset independently of selection");
    CHECK(hd2::LoadoutPickerOverlay::ClampScrollOffset(99, 12, 7) == 5,
          "ClampScrollOffset clamps bottom scroll to count - max_visible");
    CHECK(hd2::LoadoutPickerOverlay::ClampScrollOffset(2, 5, 7) == 0,
          "ClampScrollOffset stays 0 when all presets fit without scrolling");

    // Scroll window tracking (for keyboard Up/Down & initial open)
    CHECK(hd2::LoadoutPickerOverlay::ComputeScrollOffset(3, 0, 5, 7) == 0,
          "No scroll needed when preset count <= max_visible");
    CHECK(hd2::LoadoutPickerOverlay::ComputeScrollOffset(8, 0, 10, 7) == 2,
          "Scroll window shifts down to keep selected item #8 visible");
    CHECK(hd2::LoadoutPickerOverlay::ComputeScrollOffset(1, 3, 10, 7) == 1,
          "Scroll window shifts up when moving above viewport");

    // Number key mapping (top row + numpad)
    CHECK(hd2::LoadoutPickerOverlay::MapNumberVkToSlot('1') == 0, "Key '1' maps to preset index 0");
    CHECK(hd2::LoadoutPickerOverlay::MapNumberVkToSlot('9') == 8, "Key '9' maps to preset index 8");
    CHECK(hd2::LoadoutPickerOverlay::MapNumberVkToSlot(VK_NUMPAD1) == 0, "Numpad 1 maps to preset index 0");
    CHECK(hd2::LoadoutPickerOverlay::MapNumberVkToSlot(VK_NUMPAD9) == 8, "Numpad 9 maps to preset index 8");
    CHECK(hd2::LoadoutPickerOverlay::MapNumberVkToSlot('0') == -1 &&
              hd2::LoadoutPickerOverlay::MapNumberVkToSlot(VK_ESCAPE) == -1,
          "Non-1..9 keys return -1");

    // Config round-trip for unified loadout_equip_hotkey_vk (default F9, custom X2, cleared 0, legacy F10 migration)
    hd2::AppConfig cfg = hd2::DefaultConfig();
    CHECK(cfg.loadout_equip_hotkey_vk == VK_F9, "Default unified loadout_equip_hotkey_vk is F9");
    cfg.loadout_equip_hotkey_vk = VK_XBUTTON2;
    const auto j1 = hd2::ConfigToJson(cfg);
    CHECK(!j1.contains("loadout_picker_hotkey_vk"), "Serialized config no longer emits deprecated F10 picker key");
    hd2::AppConfig cfg2 = hd2::DefaultConfig();
    hd2::ConfigFromJson(j1, cfg2);
    CHECK(cfg2.loadout_equip_hotkey_vk == VK_XBUTTON2, "Config round-trips custom loadout_equip_hotkey_vk");
    cfg2.loadout_equip_hotkey_vk = 0;
    const auto j2 = hd2::ConfigToJson(cfg2);
    hd2::AppConfig cfg3 = hd2::DefaultConfig();
    hd2::ConfigFromJson(j2, cfg3);
    CHECK(cfg3.loadout_equip_hotkey_vk == 0, "Config preserves cleared loadout_equip_hotkey_vk=0");

    // Legacy migration: if old config cleared F9 (0) and kept legacy F10 picker key, carry it over
    nlohmann::json j_legacy = j2;
    j_legacy["loadout_equip_hotkey_vk"] = 0;
    j_legacy["loadout_picker_hotkey_vk"] = static_cast<int>(VK_F10);
    hd2::AppConfig cfg_legacy = hd2::DefaultConfig();
    hd2::ConfigFromJson(j_legacy, cfg_legacy);
    CHECK(cfg_legacy.loadout_equip_hotkey_vk == VK_F10,
          "Legacy config with cleared F9 migrates non-zero loadout_picker_hotkey_vk to unified key");

    // Display icon priority: clean badge-free Wiki icon first, falling back to in-game cache when Wiki is missing.
    {
        hd2::LoadoutRecognizer prio_rec;
        hd2::BgraImage game_img{4, 4, std::vector<uint8_t>(4 * 4 * 4, 10)};
        hd2::BgraImage wiki_img{4, 4, std::vector<uint8_t>(4 * 4 * 4, 220)};
        prio_rec.RegisterInGameIcon("eagle_strafing_run", game_img, 0.95f);
        prio_rec.RegisterWikiIcon("eagle_strafing_run", wiki_img);
        prio_rec.RegisterInGameIcon("custom_only_strat", game_img, 0.90f);

        const auto* got_both = prio_rec.GetCachedIcon("eagle_strafing_run");
        CHECK(got_both != nullptr && !got_both->Empty() && got_both->bgra[0] == 220,
              "GetCachedIcon prefers clean Wiki icon over in-game HUD cache when both exist");
        const auto* got_fallback = prio_rec.GetCachedIcon("custom_only_strat");
        CHECK(got_fallback != nullptr && !got_fallback->Empty() && got_fallback->bgra[0] == 10,
              "GetCachedIcon falls back to in-game cache when Wiki icon is unavailable");
    }
}

void TestHudCooldownCalibration(const std::filesystem::path& repo_root, const hd2::StratagemDatabase& db) {
    std::cout << "--- TestHudCooldownCalibration ---\n";

    // 1. ParseCooldownSeconds edge cases
    CHECK(hd2::ParseCooldownSeconds("180s") == 180, "ParseCooldownSeconds('180s') == 180");
    CHECK(hd2::ParseCooldownSeconds("480s") == 480, "ParseCooldownSeconds('480s') == 480");
    CHECK(hd2::ParseCooldownSeconds("27.5s") == 28, "ParseCooldownSeconds('27.5s') == 28");
    CHECK(hd2::ParseCooldownSeconds("3m") == 180, "ParseCooldownSeconds('3m') == 180");
    CHECK(hd2::ParseCooldownSeconds("0s") == 0, "ParseCooldownSeconds('0s') == 0");
    CHECK(hd2::ParseCooldownSeconds("N/A") == 0, "ParseCooldownSeconds('N/A') == 0");
    CHECK(hd2::ParseCooldownSeconds("") == 0, "ParseCooldownSeconds('') == 0");

    // 2. Real committed regression samples (4K GDI captures with cooldown + inbound timers)
    hd2::FastScreenCapturer cap;
    hd2::HudStratagemRecognizer hud_rec;
    hd2::HudCooldownReader cd_reader;

    auto run_sample = [&](const std::filesystem::path& png_path,
                          int full_w, int full_h,
                          const std::vector<hd2::HudCooldownCandidate>& cands,
                          const std::unordered_map<std::string, int>& slots) -> hd2::HudCooldownScanResult {
        hd2::BgraImage img;
        std::string err;
        if (!cap.LoadPng(png_path, img, err) || img.Empty()) return {};
        const auto r1 = hud_rec.Recognize(img, full_w, full_h, db, false);
        std::vector<std::string> rids;
        std::vector<hd2::StratagemColor> rcols;
        for (const auto& it : r1.items) {
            rids.push_back(it.stratagem_id);
            rcols.push_back(it.color);
        }
        return cd_reader.Analyze(img, r1.grid, r1.item_row_cys, rids, rcols, cands, slots);
    };

    auto has_timer = [](const hd2::HudCooldownScanResult& r, int sec, hd2::HudRowTimerKind kind) -> bool {
        for (const auto& row : r.rows) {
            if (row.seconds_remaining == sec && row.kind == kind) return true;
        }
        return false;
    };

    std::error_code ec;

    // 1b. Self-contained synthetic curtain-invariance & blank-HUD zero-false-positive checks (always run in CI)
    {
        hd2::BgraImage clean_icon{64, 64, std::vector<uint8_t>(64 * 64 * 4, 0)};
        hd2::BgraImage wiped_icon{64, 64, std::vector<uint8_t>(64 * 64 * 4, 0)};
        for (int y = 0; y < 64; ++y) {
            for (int x = 0; x < 64; ++x) {
                const bool glyph = ((x >= 18 && x <= 45 && y >= 14 && y <= 24) ||
                                    (x >= 26 && x <= 37 && y >= 24 && y <= 50));
                const uint8_t b = glyph ? 235 : 35;
                const uint8_t g = glyph ? 235 : 42;
                const uint8_t r = glyph ? 240 : 120;
                const size_t o = static_cast<size_t>((y * 64 + x) * 4);
                clean_icon.bgra[o + 0] = b;
                clean_icon.bgra[o + 1] = g;
                clean_icon.bgra[o + 2] = r;
                clean_icon.bgra[o + 3] = 255;

                // Simulate HD2 horizontal cooldown wipe: top half dimmed, bottom half washed white-grey
                const float lum = 0.114f * b + 0.587f * g + 0.299f * r;
                const float wv = (y < 32) ? (lum * 0.42f + 10.0f) : (lum * 0.45f + 130.0f);
                const uint8_t u = static_cast<uint8_t>(std::clamp(wv, 0.0f, 255.0f));
                wiped_icon.bgra[o + 0] = u;
                wiped_icon.bgra[o + 1] = u;
                wiped_icon.bgra[o + 2] = u;
                wiped_icon.bgra[o + 3] = 255;
            }
        }
        std::array<float, 16 * 16> f_clean{}, f_wiped{};
        const bool ok_c = hd2::HudCooldownReader::BuildCurtainIconFeature16(clean_icon, 0.0f, 0.0f, 64.0f, 64.0f, f_clean);
        const bool ok_w = hd2::HudCooldownReader::BuildCurtainIconFeature16(wiped_icon, 0.0f, 0.0f, 64.0f, 64.0f, f_wiped);
        float dot = 0.0f;
        for (size_t i = 0; i < f_clean.size(); ++i) dot += f_clean[i] * f_wiped[i];
        CHECK(ok_c && ok_w && dot >= 0.85f,
              "BuildCurtainIconFeature16 stays invariant under horizontal greyscale cooldown curtain");

        hd2::BgraImage blank_roi{480, 480, std::vector<uint8_t>(480 * 480 * 4, 24)};
        hd2::HudGridInfo synth_grid{};
        synth_grid.valid = true;
        synth_grid.ds = 1;
        synth_grid.eff_w = 1920;
        synth_grid.eff_h = 1080;
        synth_grid.col0_cx = 120.0f;
        synth_grid.pitch_x = 22.0f;
        synth_grid.pitch_y = 50.0f;
        synth_grid.anchor_y = 120.0f;
        synth_grid.med_side = 15.0f;
        const auto blank_res = cd_reader.Analyze(blank_roi, synth_grid, {}, {}, {}, {}, {});
        CHECK(blank_res.ok && blank_res.rows.empty(),
              "HudCooldownReader::Analyze produces zero false positives on blank HUD frame");
    }

    // 2. Local regression samples (when probe/regression_samples is present locally; gitignored in CI)
    const auto p1 = repo_root / L"probe" / L"regression_samples" / L"hud_20261213_225130_024_gdi_items2_blobs8.png";
    const auto p2 = repo_root / L"probe" / L"regression_samples" / L"hud_20261213_225303_071_gdi_items1_blobs7.png";
    if (std::filesystem::exists(p1, ec) && std::filesystem::exists(p2, ec)) {
        {
            const auto res = run_sample(p1, 3840, 2160, {}, {});
            CHECK(res.ok, "HudCooldownReader succeeds on 225130 GDI regression capture");
            CHECK(has_timer(res, 4 * 60 + 21, hd2::HudRowTimerKind::Cooldown),
                  "225130 reads Grenade Launcher cooldown 04:21");
            CHECK(has_timer(res, 3 * 60 + 32, hd2::HudRowTimerKind::Cooldown),
                  "225130 reads Supply Pack cooldown 03:32");
            CHECK(has_timer(res, 1 * 60 + 23, hd2::HudRowTimerKind::Cooldown),
                  "225130 reads Flame Sentry cooldown 01:23");
            int timer_cnt = 0;
            for (const auto& row : res.rows) {
                if (row.seconds_remaining >= 0) ++timer_cnt;
            }
            CHECK(timer_cnt == 3, "225130 detects exactly 3 timers (zero false positives on Reinforce/SOS/ready rows)");
            std::cout << "  225130 GDI phase2 elapsed: " << res.elapsed_ms << " ms\n";
        }

        {
            const auto res = run_sample(p2, 3840, 2160, {}, {});
            CHECK(res.ok, "HudCooldownReader succeeds on 225303 GDI regression capture (reusing last_grid pitch_y)");
            CHECK(has_timer(res, 3, hd2::HudRowTimerKind::InboundOrActive),
                  "225303 distinguishes Resupply 抵达倒计时 00:03 as InboundOrActive (NOT Cooldown!)");
            CHECK(has_timer(res, 2 * 60 + 48, hd2::HudRowTimerKind::Cooldown),
                  "225303 reads Grenade Launcher cooldown 02:48");
            CHECK(has_timer(res, 1 * 60 + 59, hd2::HudRowTimerKind::Cooldown),
                  "225303 reads Supply Pack cooldown 01:59");
            CHECK(has_timer(res, 19, hd2::HudRowTimerKind::Cooldown),
                  "225303 reads Gas Mines cooldown 00:19 (NOT confused with Inbound!)");
            std::cout << "  225303 GDI phase2 elapsed: " << res.elapsed_ms << " ms\n";
        }
    } else {
        std::cout << "  [SKIP] local probe/regression_samples not present\n";
    }

    // 3. Optional local WGC HDR captures (when present under build/debug_captures & build/data/wiki_icons)
    const auto dbg_dir = repo_root / L"build" / L"debug_captures";
    const auto wiki_dir = repo_root / L"build" / L"data" / L"wiki_icons";
    const auto hdr_011217 = dbg_dir / L"hud_20261224_011217_328_wgc_hdr_items4_blobs19.png";
    const auto hdr_011302 = dbg_dir / L"hud_20261224_011302_002_wgc_hdr_items3_blobs16.png";
    const auto hdr_005300 = dbg_dir / L"hud_20261224_005300_176_wgc_hdr_items5_blobs31.png";
    if (std::filesystem::exists(wiki_dir, ec)) {
        hd2::LoadoutRecognizer lrec;
        lrec.LoadWikiIconCache(cap, wiki_dir);

        auto make_cand = [&](const std::string& id, bool preloaded, bool has_slot, int slot) {
            hd2::HudCooldownCandidate c{};
            c.stratagem_id = id;
            c.is_preloaded_only = preloaded;
            c.has_last_hud_slot = has_slot;
            c.last_hud_slot = slot;
            if (const auto* e = db.FindById(id)) {
                c.color = e->color;
                c.base_cooldown_sec = hd2::ParseCooldownSeconds(e->cooldown);
            }
            std::array<const hd2::BgraImage*, 2> imgs{};
            const int ni = lrec.GetIconImages(id, imgs);
            for (int i = 0; i < ni && c.feat_count < 2; ++i) {
                if (imgs[i] && hd2::HudCooldownReader::BuildCurtainIconFeature16(
                                   *imgs[i], 0.0f, 0.0f,
                                   static_cast<float>(imgs[i]->width), static_cast<float>(imgs[i]->height),
                                   c.feats[static_cast<size_t>(c.feat_count)])) {
                    ++c.feat_count;
                }
            }
            return c;
        };

        const auto initial = dbg_dir / L"hud_20261231_144013_637_wgc_hdr_items8_blobs44.png";
        const auto inbound = dbg_dir / L"hud_20261231_144015_749_wgc_hdr_items0_blobs0.png";
        if (std::filesystem::exists(initial, ec) && std::filesystem::exists(inbound, ec)) {
            run_sample(initial, 3840, 2160, {}, {}); // Seed the grid before the arrows disappear.
            const auto pack = make_cand("b_1_supply_pack", false, false, 0);
            const auto res = run_sample(inbound, 3840, 2160, {pack}, {});
            hd2::HudFollowupPreview preview;
            preview.ObserveStatus(res.rows, pack.stratagem_id);
            CHECK(has_timer(res, 14, hd2::HudRowTimerKind::InboundOrActive) && preview.activating,
                  "144015 recognizes a full-color supply drop at 00:14 while the next HUD is opening");
        }

        // 011217: Inbound 00:06 (380mm) vs Cooldown 00:33 / 02:42 (120mm) / 07:00 (Supply Pack)
        if (std::filesystem::exists(hdr_011217, ec)) {
            std::vector<hd2::HudCooldownCandidate> cands = {
                make_cand("orbital_380mm_he_barrage", false, true, 0),
                make_cand("orbital_120mm_he_barrage", false, true, 5),
                make_cand("eagle_strafing_run", false, true, 6),
                make_cand("b_1_supply_pack", true, false, 0),  // Preloaded-only test!
            };
            std::unordered_map<std::string, int> slots = {
                {"orbital_380mm_he_barrage", 0},
                {"orbital_120mm_he_barrage", 5},
                {"eagle_strafing_run", 6},
                {"di_2_shield_piercer", 7},
            };
            const auto res = run_sample(hdr_011217, 3840, 2160, cands, slots);
            CHECK(res.ok, "011217 WGC HDR phase2 succeeds");
            CHECK(has_timer(res, 6, hd2::HudRowTimerKind::InboundOrActive),
                  "011217 WGC HDR classifies 抵达倒计时 00:06 as InboundOrActive");
            CHECK(has_timer(res, 33, hd2::HudRowTimerKind::Cooldown),
                  "011217 WGC HDR classifies 冷却倒计时 00:33 as Cooldown");
            CHECK(has_timer(res, 2 * 60 + 42, hd2::HudRowTimerKind::Cooldown),
                  "011217 WGC HDR reads 120mm cooldown 02:42");
            CHECK(has_timer(res, 7 * 60, hd2::HudRowTimerKind::Cooldown),
                  "011217 WGC HDR reads Supply Pack cooldown 07:00");
            bool matched_120 = false, promoted_pack = false;
            for (const auto& r : res.rows) {
                if (r.matched_stratagem_id == "orbital_120mm_he_barrage" && r.seconds_remaining == 162) {
                    matched_120 = true;
                }
                if (r.matched_stratagem_id == "b_1_supply_pack" && r.seconds_remaining == 420 &&
                    r.matched_from_preload) {
                    promoted_pack = true;
                }
            }
            CHECK(matched_120, "011217 assigns 02:42 to orbital_120mm_he_barrage via anchor + icon");
            CHECK(promoted_pack, "011217 verifies & promotes preloaded b_1_supply_pack (07:00) from live HUD icon");
            std::cout << "  011217 WGC HDR phase2 elapsed: " << res.elapsed_ms << " ms\n";
        }

        // 011302: 6 cooldown timers in a 10-row HUD with Resupply + 380mm + 120mm + Eagle Rearm + Supply Pack
        if (std::filesystem::exists(hdr_011302, ec)) {
            std::vector<hd2::HudCooldownCandidate> cands = {
                make_cand("resupply", false, false, 0),
                make_cand("orbital_380mm_he_barrage", false, true, 0),
                make_cand("orbital_120mm_he_barrage", false, true, 4),
                make_cand("eagle_strafing_run", false, true, 5),
                make_cand("b_1_supply_pack", false, true, 7),
                // Bogus preloaded stratagem NOT carried in this mission: must NEVER ghost-match!
                make_cand("a_g_16_gatling_sentry", true, false, 0),
            };
            std::unordered_map<std::string, int> slots = {
                {"orbital_380mm_he_barrage", 0},
                {"buzzard_napalm_barrage", 2},
                {"orbital_120mm_he_barrage", 4},
                {"eagle_strafing_run", 5},
                {"di_2_shield_piercer", 6},
                {"b_1_supply_pack", 7},
            };
            const auto res = run_sample(hdr_011302, 3840, 2160, cands, slots);
            CHECK(res.ok, "011302 WGC HDR phase2 succeeds");
            CHECK(has_timer(res, 2 * 60 + 58, hd2::HudRowTimerKind::Cooldown), "011302 reads Resupply 02:58");
            CHECK(has_timer(res, 3 * 60 + 38, hd2::HudRowTimerKind::Cooldown), "011302 reads 380mm 03:38");
            CHECK(has_timer(res, 47, hd2::HudRowTimerKind::Cooldown), "011302 reads 00:47");
            CHECK(has_timer(res, 1 * 60 + 58, hd2::HudRowTimerKind::Cooldown), "011302 reads 120mm 01:58");
            CHECK(has_timer(res, 1 * 60 + 40, hd2::HudRowTimerKind::Cooldown), "011302 reads Eagle Rearm 01:40");
            CHECK(has_timer(res, 6 * 60 + 15, hd2::HudRowTimerKind::Cooldown), "011302 reads Supply Pack 06:15");
            bool ghost_gatling = false;
            bool ok_resupply = false, ok_120 = false, ok_380 = false, ok_eagle = false, ok_pack = false;
            for (const auto& r : res.rows) {
                if (r.matched_stratagem_id == "a_g_16_gatling_sentry") ghost_gatling = true;
                if (r.matched_stratagem_id == "resupply" && r.seconds_remaining == 178) ok_resupply = true;
                if (r.matched_stratagem_id == "orbital_380mm_he_barrage" && r.seconds_remaining == 218) ok_380 = true;
                if (r.matched_stratagem_id == "orbital_120mm_he_barrage" && r.seconds_remaining == 118) ok_120 = true;
                if (r.matched_stratagem_id == "eagle_strafing_run" && r.seconds_remaining == 100) ok_eagle = true;
                if (r.matched_stratagem_id == "b_1_supply_pack" && r.seconds_remaining == 375) ok_pack = true;
            }
            CHECK(!ghost_gatling, "011302 does NOT falsely promote uncarried preloaded Gatling Sentry");
            CHECK(ok_resupply && ok_380 && ok_120 && ok_eagle && ok_pack,
                  "011302 maps Resupply(2:58), 380mm(3:38), 120mm(1:58), Eagle(1:40), SupplyPack(6:15) accurately");
            std::cout << "  011302 WGC HDR phase2 elapsed: " << res.elapsed_ms << " ms\n";
        }

        if (std::filesystem::exists(hdr_005300, ec)) {
            const auto res = run_sample(hdr_005300, 3840, 2160, {}, {});
            CHECK(has_timer(res, 27, hd2::HudRowTimerKind::Cooldown), "005300 reads 00:27 (Nyquist colon search)");
            CHECK(has_timer(res, 7 * 60 + 12, hd2::HudRowTimerKind::Cooldown), "005300 reads 07:12");
            CHECK(has_timer(res, 7 * 60 + 21, hd2::HudRowTimerKind::Cooldown), "005300 reads 07:21");
            std::cout << "  005300 WGC HDR phase2 elapsed: " << res.elapsed_ms << " ms\n";
        }

        const auto aa_frame = dbg_dir / L"hud_20261227_215204_912_wgc_hdr_items2_blobs10.png";
        if (std::filesystem::exists(aa_frame, ec)) {
            std::vector<hd2::HudCooldownCandidate> cands = {
                make_cand("di_2_shield_piercer", true, false, 0),
                make_cand("b_1_supply_pack", true, false, 0),
                make_cand("orbital_laser", false, true, 1),
            };
            for (const auto& entry : db.Entries()) {
                if (!hd2::IsAirSupportStratagem(entry.id, entry.color)) continue;
                auto cand = make_cand(entry.id, true, false, 0);
                cand.air_defense_only = entry.id != "eagle_strafing_run";
                cands.push_back(std::move(cand));
            }
            const auto res = run_sample(aa_frame, 3840, 2160, cands, {});
            std::vector<std::string> blocked;
            for (const auto& row : res.rows) {
                if (row.kind == hd2::HudRowTimerKind::AirDefenseBlocked) {
                    CHECK(row.seconds_remaining == -1 && row.matched_from_preload,
                          "AA rows are verified without a timer or a prior ready frame");
                    blocked.push_back(row.matched_stratagem_id);
                }
            }
            const std::vector<std::string> expected = {
                "buzzard_mini_nuke_strike", "buzzard_napalm_barrage", "eagle_strafing_run"};
            CHECK(blocked == expected, "AA matches both dashed Buzzard icons and the solid Eagle icon using Wiki only");
            CHECK(has_timer(res, 407, hd2::HudRowTimerKind::Cooldown) &&
                      has_timer(res, 4, hd2::HudRowTimerKind::InboundOrActive),
                  "AA status does not affect the adjacent 06:47 cooldown and 00:04 inbound timers");

            const auto no_icons = run_sample(aa_frame, 3840, 2160, {hd2::HudCooldownCandidate{}}, {});
            CHECK(std::none_of(no_icons.rows.begin(), no_icons.rows.end(), [](const auto& row) {
                      return !row.matched_stratagem_id.empty();
                  }), "AA text alone cannot create a sector without an icon match");
        }
    }

    // 4. StratagemCooldownTracker deterministic state machine tests
    {
        hd2::StratagemCooldownTracker tracker;
        hd2::WheelItem w120{};
        w120.stratagem_id = "orbital_120mm_he_barrage";
        w120.color = hd2::StratagemColor::Red;
        w120.db_verified = true;
        w120.on_cooldown = false;

        hd2::WheelItem wreinf{};
        wreinf.stratagem_id = "reinforce";
        wreinf.color = hd2::StratagemColor::Yellow;
        wreinf.db_verified = true;
        wreinf.on_cooldown = false;

        // Step A: User calls 120mm -> CalledPending does NOT prematurely block ready item.
        tracker.OnStratagemCalled("orbital_120mm_he_barrage", 10000ULL);
        std::vector<hd2::WheelItem> items = {wreinf, w120};
        tracker.ApplyToWheelItems(items, db, 11000ULL);
        CHECK(items[1].cooldown_kind == hd2::CooldownStateKind::Ready,
              "Calling stratagem does not show bogus cooldown while item is not blocked");

        // Step B: Ball lands -> HUD shows Inbound 00:06
        items[1].on_cooldown = true;
        hd2::HudCooldownObservation obs_in{};
        obs_in.matched_stratagem_id = "orbital_120mm_he_barrage";
        obs_in.kind = hd2::HudRowTimerKind::InboundOrActive;
        obs_in.seconds_remaining = 6;
        obs_in.min_digit_score = 0.92f;
        obs_in.min_digit_margin = 0.35f;
        tracker.OnHudCooldownObservations({obs_in}, db, 15000ULL, 15000ULL);
        CHECK(tracker.ApplyToWheelItems(items, db, 17000ULL), "Inbound countdown is ticking at t+2s");
        CHECK(items[1].cooldown_kind == hd2::CooldownStateKind::InboundOrActive &&
                  items[1].cooldown_remaining_sec == 4,
              "Inbound ticks down accurately from 6s -> 4s");
        tracker.ApplyToWheelItems(items, db, 25000ULL);
        CHECK(items[1].cooldown_kind == hd2::CooldownStateKind::InboundOrActive &&
                  items[1].cooldown_remaining_sec == -1,
              "After inbound hits 0 (barrage active), stays InboundOrActive without falsely flipping Ready");

        // Step C: Barrage finishes -> HUD shows true cooldown 02:33 (153s, ship-upgraded!)
        hd2::HudCooldownObservation obs_cd{};
        obs_cd.matched_stratagem_id = "orbital_120mm_he_barrage";
        obs_cd.kind = hd2::HudRowTimerKind::Cooldown;
        obs_cd.seconds_remaining = 153;
        obs_cd.min_digit_score = 0.93f;
        obs_cd.min_digit_margin = 0.38f;
        tracker.OnHudCooldownObservations({obs_cd}, db, 40000ULL, 40000ULL);
        CHECK(tracker.ApplyToWheelItems(items, db, 50000ULL), "Calibrated cooldown ticks locally");
        CHECK(items[1].cooldown_kind == hd2::CooldownStateKind::CooldownCalibrated &&
                  items[1].cooldown_remaining_sec == 143 &&
                  items[1].cooldown_total_sec == 153,
              "Auto-learns upgraded total_sec=153 after Inbound->Cooldown and ticks accurately to 143s");

        // Step D: Anti-glitch guard rejects single non-crisp occlusion jump (e.g. P2 makes 143 look like 193)
        hd2::HudCooldownObservation obs_glitch{};
        obs_glitch.matched_stratagem_id = "orbital_120mm_he_barrage";
        obs_glitch.kind = hd2::HudRowTimerKind::Cooldown;
        obs_glitch.seconds_remaining = 193;
        obs_glitch.min_digit_score = 0.79f;
        obs_glitch.min_digit_margin = 0.17f;
        tracker.OnHudCooldownObservations({obs_glitch}, db, 50000ULL, 50000ULL);
        tracker.ApplyToWheelItems(items, db, 50000ULL);
        CHECK(items[1].cooldown_remaining_sec == 143,
              "Anti-glitch guard rejects single non-crisp large jump during occlusion");

        // Step E: Ready arrows return on HUD -> instant calibration to Ready!
        hd2::HudGridInfo g{};
        g.valid = true;
        g.pitch_y = 45.0f;
        g.anchor_y = 200.0f;
        hd2::WheelItem ready_120 = w120;
        ready_120.on_cooldown = false;
        tracker.OnHudReadyItems({ready_120}, {200.0f}, g, {wreinf, ready_120}, db, 200000ULL);
        items[1].on_cooldown = false;
        tracker.ApplyToWheelItems(items, db, 200000ULL);
        CHECK(items[1].cooldown_kind == hd2::CooldownStateKind::Ready &&
                  items[1].cooldown_remaining_sec == -1,
              "Ready arrows on HUD immediately reset cooldown tracker to Ready");

        // Step F: Depleted state (0/3 Orbital Laser)
        hd2::WheelItem wlaser{};
        wlaser.stratagem_id = "orbital_laser";
        wlaser.color = hd2::StratagemColor::Red;
        wlaser.db_verified = true;
        wlaser.on_cooldown = true;
        hd2::HudCooldownObservation obs_dep{};
        obs_dep.matched_stratagem_id = "orbital_laser";
        obs_dep.kind = hd2::HudRowTimerKind::Depleted;
        tracker.OnHudCooldownObservations({obs_dep}, db, 210000ULL, 210000ULL);
        std::vector<hd2::WheelItem> litems = {wlaser};
        CHECK(!tracker.ApplyToWheelItems(litems, db, 211000ULL), "Depleted does not trigger 1Hz timer");
        CHECK(litems[0].cooldown_kind == hd2::CooldownStateKind::Depleted,
              "Depleted stratagem displays Depleted state cleanly");

        // Step G: Short Eagle single-charge cooldown (<=20s) after a prior 120s Eagle Rearm resets total_sec cleanly!
        hd2::WheelItem weagle{};
        weagle.stratagem_id = "eagle_500kg_bomb";
        weagle.color = hd2::StratagemColor::Red;
        weagle.db_verified = true;
        weagle.on_cooldown = true;
        hd2::HudCooldownObservation obs_rearm{};
        obs_rearm.matched_stratagem_id = "eagle_500kg_bomb";
        obs_rearm.kind = hd2::HudRowTimerKind::Cooldown;
        obs_rearm.seconds_remaining = 120;
        obs_rearm.min_digit_score = 0.94f;
        obs_rearm.min_digit_margin = 0.40f;
        tracker.OnHudCooldownObservations({obs_rearm}, db, 300000ULL, 300000ULL);
        std::vector<hd2::WheelItem> eitems = {weagle};
        tracker.ApplyToWheelItems(eitems, db, 305000ULL);
        CHECK(eitems[0].cooldown_total_sec >= 120, "Eagle Rearm sets total_sec >= 120s");

        // Eagle returns to Ready -> clears stale 120s total_sec
        hd2::WheelItem ready_eagle = weagle;
        ready_eagle.on_cooldown = false;
        tracker.OnHudReadyItems({ready_eagle}, {245.0f}, g, {wreinf, ready_eagle}, db, 430000ULL);
        // Next single-charge throw enters short 12s cooldown
        hd2::HudCooldownObservation obs_short{};
        obs_short.matched_stratagem_id = "eagle_500kg_bomb";
        obs_short.kind = hd2::HudRowTimerKind::Cooldown;
        obs_short.seconds_remaining = 12;
        obs_short.min_digit_score = 0.94f;
        obs_short.min_digit_margin = 0.40f;
        tracker.OnHudCooldownObservations({obs_short}, db, 440000ULL, 440000ULL);
        eitems[0].on_cooldown = true;
        tracker.ApplyToWheelItems(eitems, db, 442000ULL);
        CHECK(eitems[0].cooldown_remaining_sec == 10 && eitems[0].cooldown_total_sec <= 20,
              "Short Eagle single-charge cooldown resets total_sec cleanly (not stuck at 120s rearm)");

        hd2::HudCooldownObservation aa{};
        aa.kind = hd2::HudRowTimerKind::AirDefenseBlocked;
        aa.matched_stratagem_id = weagle.stratagem_id;
        aa.matched_from_preload = true;
        const auto added = tracker.OnHudCooldownObservations({aa}, db, 443000, 443020);
        CHECK(added.size() == 1 && added.front() == weagle.stratagem_id,
              "A verified AA observation promotes an unpinned aircraft");
        tracker.OnHudReadyItems({w120}, {200.0f}, g, {weagle, w120}, db, 443500);
        CHECK(!tracker.ApplyToWheelItems(eitems, db, 443500) &&
                  eitems[0].cooldown_kind == hd2::CooldownStateKind::AirDefenseBlocked &&
                  eitems[0].cooldown_remaining_sec == -1 && eitems[0].cooldown_total_sec == 0 &&
                  eitems[0].cooldown_progress == 0.0f && hd2::IsWheelItemBlockedByCooldown(eitems[0]),
              "AA replaces the old clock, stays blocked, and never seeds a fallback countdown");
        CHECK(tracker.HasFreshAirDefenseBlock(weagle.stratagem_id, 445000) &&
                  !tracker.HasFreshAirDefenseBlock(weagle.stratagem_id, 445001),
              "An old AA observation cannot indefinitely suppress a direct hotkey");
        tracker.OnHudCooldownObservations({obs_short}, db, 446000, 446010);
        CHECK(tracker.ApplyToWheelItems(eitems, db, 447000) && eitems[0].cooldown_remaining_sec == 11,
              "A real countdown can replace an AA block");
        tracker.OnHudCooldownObservations({aa}, db, 448000, 448010);
        tracker.OnHudReadyItems({ready_eagle}, {245.0f}, g, {ready_eagle}, db, 449000);
        CHECK(tracker.OnHudCooldownObservations({aa}, db, 448000, 449050).empty() &&
                  !tracker.HasFreshAirDefenseBlock(weagle.stratagem_id, 449050) &&
                  tracker.FindEntry(weagle.stratagem_id)->kind == hd2::CooldownStateKind::Ready,
              "Ready arrows immediately clear AA even when a previous scan replies late");
        for (const auto* id : {"eagle_rearm", "buzzard_rearm", "orbital_120mm_he_barrage", "resupply"}) {
            aa.matched_stratagem_id = id;
            CHECK(tracker.OnHudCooldownObservations({aa}, db, 450000, 450000).empty() &&
                      !tracker.HasFreshAirDefenseBlock(id, 450000),
                  std::string("Never apply an AA block to ") + id);
        }
    }
}

void TestDisruptorPhaseAndUpgrades(const std::filesystem::path& repo, const hd2::StratagemDatabase& db) {
    std::cout << "--- TestDisruptorPhaseAndUpgrades ---\n";

    // 1. DisruptorPhaseTracker (2.004s period, 215ms wipe, first-arrow-freeze timing)
    {
        hd2::DisruptorPhaseTracker pt{};
        CHECK(!pt.IsPhaseFresh(10000ULL), "Phase tracker starts unlocked");
        CHECK(pt.SafeWindowRemainingFraction(10000ULL) < 0.0f, "Unlocked phase returns negative safe fraction");
        CHECK(pt.NextCleanCaptureTickMs(10000ULL) == 10000ULL + hd2::DisruptorPhaseTracker::kUnlockedPollIntervalMs,
              "Unlocked phase schedules 420ms poll");

        // Exact wipe observation at t=10000ms (observed mid-wipe at t=10080ms)
        pt.ObserveExactWipeStart(10000ULL, 10080ULL);
        CHECK(pt.IsPhaseFresh(10500ULL), "Exact wipe observation locks phase");
        CHECK(pt.IsInWipeWindow(10100ULL), "t+100ms is inside 215ms wipe window");
        CHECK(pt.IsInWipeWindow(12104ULL), "Next cycle t+2004+100ms is also inside 215ms wipe window");
        CHECK(!pt.IsInWipeWindow(10500ULL), "t+500ms is inside clean safe window");
        CHECK(pt.IsInWipeWindow(11990ULL), "14ms before next wipe is inside 25ms lead guard");
        CHECK(pt.SafeWindowRemainingFraction(10100ULL) == 0.0f, "Safe fraction is 0.0 during wipe");
        const float frac_start = pt.SafeWindowRemainingFraction(10250ULL);
        const float frac_mid = pt.SafeWindowRemainingFraction(11100ULL);
        CHECK(frac_start > 0.90f && frac_start <= 1.0f, "Safe fraction starts near 1.0 right after wipe");
        CHECK(frac_mid > 0.40f && frac_mid < 0.60f, "Safe fraction reaches ~0.5 halfway through cycle");
        CHECK(pt.NextCleanCaptureTickMs(10100ULL) == 10240ULL, "Mid-wipe schedules current cycle +240ms capture");
        CHECK(pt.NextCleanCaptureTickMs(10500ULL) == 12244ULL, "Clean window schedules next cycle +240ms capture");

        // EMA drift absorption (+10ms drift -> +5ms smooth shift)
        pt.ObserveExactWipeStart(12014ULL, 12220ULL);
        CHECK(pt.anchor_wipe_ms == 10005ULL, "EMA drift smoothing absorbs half of small phase drift");

        // First-arrow-freeze EvaluateCallTiming:
        // Anchor is now 10005ms -> current wipe at 12009ms, next wipe at 14013ms.
        const auto d_clean = pt.EvaluateCallTiming(12600ULL, 12260ULL, /*reopens=*/true, 45, 45);
        CHECK(d_clean.fire_immediately, "Clean safe window fires immediately with 0ms delay");

        // 120ms before next wipe (13893ms): click-confirm (lead=85ms) fires immediately, reopen (lead=185ms) defers!
        const auto d_click_ok = pt.EvaluateCallTiming(13893ULL, 12260ULL, /*reopens=*/false, 0, 45);
        const auto d_reopen_defer = pt.EvaluateCallTiming(13893ULL, 12260ULL, /*reopens=*/true, 45, 45);
        CHECK(d_click_ok.fire_immediately, "Click-confirm beats imminent wipe with 120ms margin (>85ms)");
        CHECK(!d_reopen_defer.fire_immediately && d_reopen_defer.wait_until_capture_ms == 14013ULL + 240ULL,
              "Reopen call defers cleanly to next wipe +240ms when margin < 185ms");

        // 50ms before next wipe (13963ms): even click-confirm defers cleanly
        const auto d_click_defer = pt.EvaluateCallTiming(13963ULL, 12260ULL, /*reopens=*/false, 0, 45);
        CHECK(!d_click_defer.fire_immediately && d_click_defer.wait_until_capture_ms == 14013ULL + 240ULL,
              "Click-confirm defers cleanly when <85ms before next wipe");

        // Mid-wipe call (14100ms): defers to 14013 + 240
        const auto d_mid_wipe = pt.EvaluateCallTiming(14100ULL, 12260ULL, /*reopens=*/false, 0, 45);
        CHECK(!d_mid_wipe.fire_immediately && d_mid_wipe.wait_until_capture_ms == 14013ULL + 240ULL,
              "Mid-wipe call defers until wipe settles");

        // Stale capture from before the 14013ms wipe called at 14500ms: triggers immediate fresh recapture
        const auto d_stale = pt.EvaluateCallTiming(14500ULL, 12260ULL, /*reopens=*/false, 0, 45);
        CHECK(!d_stale.fire_immediately && d_stale.wait_until_capture_ms == 14500ULL,
              "Stale pre-wipe capture triggers immediate recapture");

        // Input freeze invalidates phase lock; unlocked fallback honors 1350ms freshness
        pt.MarkInputFreezeOccurred();
        CHECK(!pt.IsPhaseFresh(14600ULL), "MarkInputFreezeOccurred invalidates locked phase");
        CHECK(pt.EvaluateCallTiming(15000ULL, 14200ULL, false, 0, 45).fire_immediately,
              "Unlocked fallback fires immediately on fresh <=1350ms capture");
        CHECK(!pt.EvaluateCallTiming(16000ULL, 14200ULL, false, 0, 45).fire_immediately,
              "Unlocked fallback recaptures when capture >1350ms old");

        // ObserveWipeTransition ignores coarse >900ms bracket and locks tight bracket
        pt.ObserveWipeTransition(20000ULL, 21200ULL);
        CHECK(!pt.IsPhaseFresh(21200ULL), "Coarse >900ms transition span does not lock phase");
        pt.ObserveWipeTransition(22000ULL, 22420ULL);
        CHECK(pt.IsPhaseFresh(22500ULL) && pt.anchor_wipe_ms == 22210ULL,
              "Tight transition span locks phase at midpoint");
    }

    // 2. BuildDisruptorPinnedWheelItems, IsWheelItemBlockedByCooldown, DidDisruptorCodesRotate
    {
        hd2::WheelItem p_reinf{};
        p_reinf.stratagem_id = "reinforce";
        p_reinf.name_zh = "增援";
        p_reinf.name_en = "Reinforce";
        p_reinf.code = hd2::StringToCode("UDRLU");
        p_reinf.color = hd2::StratagemColor::Yellow;
        p_reinf.db_verified = true;

        hd2::WheelItem p_500{};
        p_500.stratagem_id = "eagle_500kg_bomb";
        p_500.name_zh = "飞鹰500kg炸弹";
        p_500.name_en = "Eagle 500kg Bomb";
        p_500.code = hd2::StringToCode("URDDD");
        p_500.color = hd2::StratagemColor::Red;
        p_500.db_verified = true;

        const std::vector<hd2::WheelItem> pinned = {p_reinf, p_500};

        hd2::WheelItem live_500 = p_500;
        live_500.code = hd2::StringToCode("LLUDR");
        live_500.db_verified = false;
        live_500.scrambled_live = true;

        hd2::WheelItem live_extra{};
        live_extra.stratagem_id = "";
        live_extra.display_name = "干扰实时码";
        live_extra.code = hd2::StringToCode("RRUU");
        live_extra.color = hd2::StratagemColor::Yellow;
        live_extra.unknown_new = true;
        live_extra.scrambled_live = true;

        const auto merged = hd2::BuildDisruptorPinnedWheelItems(pinned, {live_500, live_extra});
        CHECK(merged.size() == 3, "BuildDisruptorPinnedWheelItems keeps pinned order and appends extra row");
        CHECK(merged[0].stratagem_id == "reinforce" && merged[0].on_cooldown && merged[0].scrambled_live,
              "Absent Reinforce under Disruptor is marked on_cooldown & scrambled_live");
        CHECK(hd2::IsWheelItemBlockedByCooldown(merged[0]),
              "Absent scrambled Reinforce is blocked so static DB code is never fired");
        hd2::WheelItem normal_reinf = p_reinf;
        normal_reinf.on_cooldown = true;
        CHECK(!hd2::IsWheelItemBlockedByCooldown(normal_reinf),
              "Normal non-scrambled Reinforce remains cooldown-exempt");
        CHECK(merged[1].stratagem_id == "eagle_500kg_bomb" && !merged[1].on_cooldown &&
                  merged[1].code == hd2::StringToCode("LLUDR") && merged[1].scrambled_live,
              "Icon-matched pinned stratagem receives live scrambled code at original sector angle");
        CHECK(pinned[1].code == hd2::StringToCode("URDDD"),
              "Canonical mission_pinned_items is NEVER mutated by Disruptor overlay");
        CHECK(merged[2].unknown_new && merged[2].code == hd2::StringToCode("RRUU"),
              "Unmatched extra live row is appended after pinned sectors");

        // DidDisruptorCodesRotate
        auto next_live = merged;
        CHECK(!hd2::DidDisruptorCodesRotate(merged, next_live), "Identical scrambled codes report no rotation");
        next_live[1].code = hd2::StringToCode("DDUUL");
        CHECK(hd2::DidDisruptorCodesRotate(merged, next_live), "Changed icon-matched code reports rotation");
    }

    // 3. Real 4K HUD recognizer tests: icon identity recovery, icon-vs-code DB-collision detection, red header sanity
    const auto dir = repo / L"probe" / L"regression_samples";
    std::error_code ec;
    if (std::filesystem::exists(dir, ec) && !ec) {
        hd2::FastScreenCapturer loader;
        std::string err;
        hd2::BgraImage two_row_img;
        const auto two_row_png = dir / L"hud_20261213_225130_024_gdi_items2_blobs8.png";
        if (loader.LoadPng(two_row_png, two_row_img, err) && !two_row_img.Empty()) {
            hd2::HudStratagemRecognizer rec;
            const auto baseline = rec.Recognize(two_row_img, 3840, 2160, db, /*force_disruptor_mode=*/false);
            CHECK(baseline.ok && baseline.items.size() == 2, "Baseline 4K 2-row sample recognizes 2 items");
            CHECK(!baseline.red_header_detected, "Normal 4K HUD does not false-trigger DetectDisruptorRedHeader");
            CHECK(!baseline.wipe_in_progress_detected, "Normal 4K HUD does not false-trigger wipe detection");

            // Build exact HudIconCandidates from the 2 recognized icons
            std::vector<hd2::HudIconCandidate> real_cands;
            std::vector<hd2::HudIconCandidate> swapped_cands;
            for (size_t i = 0; i < baseline.items.size(); ++i) {
                const auto& it = baseline.items[i];
                if (it.icon.Empty()) continue;
                std::array<float, 16 * 16> feat{};
                if (hd2::HudStratagemRecognizer::BuildCurtainIconFeature16(
                        it.icon, 0.0f, 0.0f,
                        static_cast<float>(it.icon.width), static_cast<float>(it.icon.height),
                        feat)) {
                    hd2::HudIconCandidate c{};
                    c.stratagem_id = it.stratagem_id;
                    c.name_zh = it.name_zh;
                    c.name_en = it.name_en;
                    c.canonical_code = it.code;
                    c.color = it.color;
                    c.is_mission_known = true;
                    c.feat_count = 1;
                    c.feats[0] = feat;
                    real_cands.push_back(c);

                    // Construct a DB-collision test candidate: exact same icon & color, but DIFFERENT stratagem ID!
                    hd2::HudIconCandidate wrong = c;
                    wrong.stratagem_id = "synthetic_other_" + std::to_string(i);
                    wrong.name_zh = "干扰测试战备" + std::to_string(i);
                    wrong.name_en = "Synthetic Test " + std::to_string(i);
                    wrong.canonical_code = hd2::StringToCode("LLLLL");
                    swapped_cands.push_back(std::move(wrong));
                }
            }
            CHECK(real_cands.size() == 2, "Built 16x16 curtain icon features for both 4K HUD rows");

            if (real_cands.size() == 2) {
                // 3a. Icon identity recovery under Disruptor (empty DB simulates scrambled codes)
                hd2::StratagemDatabase empty_db;
                hd2::HudStratagemRecognizer rec_dis;
                const auto dis_res = rec_dis.Recognize(
                    two_row_img, 3840, 2160, empty_db, /*force_disruptor_mode=*/false, &real_cands);
                CHECK(dis_res.ok && dis_res.auto_disruptor_detected && dis_res.disruptor_detected,
                      "Scrambled 4K frame with icon candidates detects Disruptor");
                CHECK(dis_res.items.size() == 2 &&
                          dis_res.items[0].stratagem_id == baseline.items[0].stratagem_id &&
                          dis_res.items[1].stratagem_id == baseline.items[1].stratagem_id &&
                          !dis_res.items[0].unknown_new && !dis_res.items[1].unknown_new &&
                          dis_res.items[0].scrambled_live && dis_res.items[1].scrambled_live,
                      "Icon-based identity recovery restores both real stratagem IDs & names under Disruptor");

                // 3b. Icon-vs-code conflict catches 100% DB-collision scrambled frames!
                hd2::HudStratagemRecognizer rec_conflict;
                const auto conf_res = rec_conflict.Recognize(
                    two_row_img, 3840, 2160, db, /*force_disruptor_mode=*/false, &swapped_cands);
                CHECK(conf_res.icon_code_conflict_rows >= 1,
                      "Icon-vs-code conflict detects real-DB-code collision on scrambled rows");
                CHECK(conf_res.auto_disruptor_detected && conf_res.disruptor_detected,
                      "Icon-vs-code conflict triggers auto_disruptor_detected even when 100% codes exist in DB");
            }

            // 3c. ResetGridHint clears cached grid geometry without breaking subsequent recognition
            rec.ResetGridHint();
            const auto after_reset = rec.Recognize(two_row_img, 3840, 2160, db, false);
            CHECK(after_reset.ok && after_reset.items.size() == 2,
                  "ResetGridHint cleanly allows fresh grid re-calibration");

            // 3d. LoadoutRecognizer self-healing: rejects/purges poisoned in-game icons contradicting Wiki icon
            if (baseline.items.size() == 2 && !baseline.items[0].icon.Empty() && !baseline.items[1].icon.Empty()) {
                hd2::LoadoutRecognizer lr;
                lr.RegisterWikiIcon(baseline.items[0].stratagem_id, baseline.items[0].icon);
                CHECK(!lr.RegisterInGameIcon(baseline.items[0].stratagem_id, baseline.items[1].icon, 0.95f),
                      "RegisterInGameIcon rejects poisoned icon contradicting authoritative Wiki icon");
                CHECK(lr.RegisterInGameIcon(baseline.items[0].stratagem_id, baseline.items[0].icon, 0.95f),
                      "RegisterInGameIcon accepts clean icon matching authoritative Wiki icon");

                // Simulate pre-existing poisoned disk cache loaded BEFORE Wiki icons
                hd2::LoadoutRecognizer lr2;
                CHECK(lr2.RegisterInGameIcon(baseline.items[0].stratagem_id, baseline.items[1].icon, 0.90f),
                      "Pre-existing poisoned in-game icon registers before Wiki cache exists");
                lr2.RegisterWikiIcon(baseline.items[0].stratagem_id, baseline.items[0].icon);
                CHECK(lr2.PurgeMismatchedInGameIcons() == 1 && !lr2.HasInGameIcon(baseline.items[0].stratagem_id),
                      "PurgeMismatchedInGameIcons auto-purges pre-existing poisoned icon against Wiki");
            }
        }
    }

    // 4. Config serialization & ShouldArmDeferHoldGuard for zero-close Disruptor auto-defer
    {
        hd2::AppConfig def_cfg{};
        CHECK(def_cfg.disruptor_auto_defer_call, "AppConfig::disruptor_auto_defer_call defaults to true");
        def_cfg.disruptor_auto_defer_call = false;
        const auto j = hd2::ConfigToJson(def_cfg);
        hd2::AppConfig roundtrip{};
        hd2::ConfigFromJson(j, roundtrip);
        CHECK(!roundtrip.disruptor_auto_defer_call,
              "AppConfig::disruptor_auto_defer_call round-trips false through JSON");

        hd2::DisruptorPhaseTracker ph;
        // Unlocked + initial scan still running (only pre-open code cached) -> arm hold-extend
        CHECK(ph.ShouldArmDeferHoldGuard(/*now=*/10100, /*cap=*/9500, /*scanning=*/true, /*opened=*/10000, 35),
              "Unlocked initial scan arms zero-close Disruptor hold guard");
        // Unlocked + fresh post-open scan -> do NOT arm hold guard (0ms immediate release)
        CHECK(!ph.ShouldArmDeferHoldGuard(/*now=*/10400, /*cap=*/10180, /*scanning=*/false, /*opened=*/10000, 35),
              "Unlocked fresh post-open scan does not arm hold guard");
        // Unlocked + stale (>1.35s) scan -> arm hold guard so we refresh before firing
        CHECK(ph.ShouldArmDeferHoldGuard(/*now=*/11600, /*cap=*/10180, /*scanning=*/false, /*opened=*/10000, 35),
              "Unlocked stale (>1.35s) scan arms hold guard");

        // Phase locked at wipe=20000 (next wipe=22004, clean window starts at 20215)
        ph.ObserveExactWipeStart(20000, 20240);
        CHECK(!ph.ShouldArmDeferHoldGuard(/*now=*/20600, /*cap=*/20250, false, 20200, 35),
              "Phase-locked middle of clean window leaves Ctrl UP untouched (0ms path)");
        CHECK(ph.ShouldArmDeferHoldGuard(/*now=*/21900, /*cap=*/20250, false, 20200, 35),
              "Phase-locked approaching wipe (<145ms left) arms zero-close hold guard");
        CHECK(ph.ShouldArmDeferHoldGuard(/*now=*/22080, /*cap=*/20250, false, 20200, 35),
              "Phase-locked mid-wipe animation arms zero-close hold guard");
        CHECK(ph.ShouldArmDeferHoldGuard(/*now=*/22500, /*cap=*/20250, false, 20200, 35),
              "Phase-locked stale pre-wipe codes arm zero-close hold guard");
    }
}

void TestWave1P0Fixes() {
    std::cout << "--- TestWave1P0Fixes ---\n";

    // 1. Day-0 Warbond stratagems alongside >=2 clean DB-verified stratagems must NOT trigger Disruptor mode.
    CHECK(!hd2::HudStratagemRecognizer::ShouldTriggerAutoDisruptor(
              /*any_shifted_left=*/false, /*red_header=*/false,
              /*crisp_unknown=*/2, /*color_conflict=*/0, /*icon_code_conflict=*/0,
              /*crisp_clean_exact=*/2, /*cand_rows=*/4),
          "2 Day-0 unknown Warbond rows + 2 clean DB rows without red header do NOT trigger Disruptor");
    CHECK(!hd2::HudStratagemRecognizer::ShouldTriggerAutoDisruptor(
              false, false, 3, 0, 0, 2, 5),
          "3 Day-0 unknown rows + 2 clean DB rows without red header do NOT trigger Disruptor");
    CHECK(hd2::HudStratagemRecognizer::ShouldTriggerAutoDisruptor(
              false, false, 2, 0, 0, 0, 2),
          "2 unknown rows + 0 clean DB rows still trigger real Disruptor");
    CHECK(hd2::HudStratagemRecognizer::ShouldTriggerAutoDisruptor(
              false, false, 2, 0, 0, 1, 3),
          "2 unknown rows + 1 clean DB row still trigger real Disruptor");
    CHECK(hd2::HudStratagemRecognizer::ShouldTriggerAutoDisruptor(
              false, true, 2, 0, 0, 2, 4),
          "2 unknown rows + crimson red header still trigger Disruptor even with 2 coincidental clean rows");
    CHECK(!hd2::HudStratagemRecognizer::ShouldTriggerAutoDisruptor(
              true, true, 4, 2, 2, 0, 4),
          "Mid-slide frame never triggers auto Disruptor");

    // 2. Swallowed F9 picker confirm keys (Enter/Space/1-9) preserve auto-equip ignore_vk until KEYUP.
    CHECK(hd2::InputEngine::ShouldPreserveAutoEquipIgnoreKey(
              VK_RETURN, /*async_down=*/false, /*swallowed_vk=*/VK_RETURN, /*sw_tick=*/10000ULL, /*now=*/10050ULL),
          "Swallowed picker Enter stays ignored while held despite GetAsyncKeyState==0");
    CHECK(hd2::InputEngine::ShouldPreserveAutoEquipIgnoreKey(
              '1', /*async_down=*/false, /*swallowed_vk=*/'1', /*sw_tick=*/10000ULL, /*now=*/10200ULL),
          "Swallowed picker number key stays ignored while held");
    CHECK(!hd2::InputEngine::ShouldPreserveAutoEquipIgnoreKey(
              VK_RETURN, /*async_down=*/false, /*swallowed_vk=*/0, /*sw_tick=*/10000ULL, /*now=*/10050ULL),
          "Released picker Enter (swallowed_vk cleared on KEYUP) is not ignored");
    CHECK(!hd2::InputEngine::ShouldPreserveAutoEquipIgnoreKey(
              VK_RETURN, /*async_down=*/false, /*swallowed_vk=*/VK_RETURN, /*sw_tick=*/10000ULL, /*now=*/13000ULL),
          "Stale swallowed picker key past timeout is not ignored");
    CHECK(hd2::InputEngine::ShouldPreserveAutoEquipIgnoreKey(
              VK_F9, /*async_down=*/true, /*swallowed_vk=*/0, /*sw_tick=*/0, /*now=*/10050ULL),
          "Non-swallowed F9 launch key remains ignored while GetAsyncKeyState is down");

    // 3. Updater .sha256 sidecar parser (single-line, multi-line matching filename, binary '*', malformed rejection).
    {
        const std::string h1 = "5944e8da70ec325d8825cdeb9cf258f22a47db381d6ba4a813e6808a2ec33872";
        const std::string h2 = "aabbccdd00112233445566778899aabbccddeeff00112233445566778899aabb";
        CHECK(hd2::ParseSha256SidecarText(h1 + "  HD2StratagemWheel-v1.4.6-win64.zip\n",
                                          "HD2StratagemWheel-v1.4.6-win64.zip") == h1,
              "ParseSha256SidecarText parses standard sha256sum sidecar");
        CHECK(hd2::ParseSha256SidecarText(
                  h1 + "  other.zip\r\n" +
                  "AABBCCDD00112233445566778899AABBCCDDEEFF00112233445566778899AABB *HD2StratagemWheel-v1.4.6-win64.zip\r\n",
                  "HD2StratagemWheel-v1.4.6-win64.zip") == h2,
              "ParseSha256SidecarText matches target asset filename case-insensitively and normalizes lowercase");
        CHECK(hd2::ParseSha256SidecarText("not-a-valid-hash  HD2StratagemWheel-v1.4.6-win64.zip\n",
                                          "HD2StratagemWheel-v1.4.6-win64.zip").empty(),
              "ParseSha256SidecarText rejects malformed hash");
        CHECK(hd2::ParseSha256SidecarText(h1 + "0  too-long.zip\n", "too-long.zip").empty(),
              "ParseSha256SidecarText rejects 65-char hex token");
    }
}

}  // namespace

int main(int argc, char** argv) {
    bool run_live_update = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--live-update") {
            run_live_update = true;
        }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const auto repo = FindRepoRoot();
    std::cout << "Repo root: " << hd2::WideToUtf8(repo.wstring()) << "\n";

    TestUtf8AndConfig();
    hd2::StratagemDatabase db;
    TestDatabase(repo, db);
    TestHd2SettingsParser();
    TestHudRegressionSamples(repo, db);
    TestSvgRasterizer();
    TestGamepadAndWheelMath();
    TestLoadoutAutoEquipLocator(db);
    TestOpenKeyHold();
    TestMouseOpenKeySupport();
    TestUpdater(repo);
    TestLowRiskReliabilityFixes();
    TestCognitiveDisruptor(repo, db);
    TestWgcHdrCaptureAndToneMapping();
    TestWheelSyncStateLogic();
    TestAutoEquipDebugQueue();
    TestWheelFollowupPreview(repo, db);
    TestHudSettleScheduleAndDefaults();
    TestMidSlideHudPreRecognition(db);
    TestLoadoutShareCode(db);
    TestLoadoutPickerLogic();
    TestHudCooldownCalibration(repo, db);
    TestDisruptorPhaseAndUpgrades(repo, db);
    TestWave1P0Fixes();

    if (run_live_update) {
        std::cout << "--- TestUpdaterLiveGitHub ---\n";
        const auto chk = hd2::CheckForUpdates("1.3.1");
        CHECK(chk.ok, "Live GitHub CheckForUpdates succeeds");
        CHECK(chk.update_available, "Live GitHub release is newer than 1.3.1");
        CHECK(!chk.release.download_url.empty(), "Live GitHub release has downloadable ZIP URL");
        if (chk.ok && !chk.release.download_url.empty()) {
            std::cout << "  Live latest: " << chk.release.tag_name
                      << " (" << chk.release.asset_name << ", " << chk.release.asset_size << " bytes"
                      << ", sha256=" << (chk.release.sha256.empty() ? "none" : chk.release.sha256.substr(0, 12) + "...") << ")\n";
            std::error_code ec;
            const auto dummy_target = std::filesystem::temp_directory_path(ec) / L"hd2_live_upd_dummy";
            std::filesystem::create_directories(dummy_target, ec);
            int progress_events = 0;
            const auto staged = hd2::DownloadAndStageUpdate(
                chk.release, dummy_target, dummy_target / L"HD2StratagemWheel.exe", &db, nullptr,
                [&](hd2::UpdateStagePhase, uint64_t, uint64_t) { ++progress_events; });
            CHECK(staged.ok, "Live DownloadAndStageUpdate downloads, verifies SHA-256, and extracts cleanly");
            CHECK(progress_events > 0, "Live DownloadAndStageUpdate reports progress callbacks");
            CHECK(!staged.verified_sha256.empty(), "Live DownloadAndStageUpdate computes verified SHA-256");
            if (!staged.staging_dir.empty()) std::filesystem::remove_all(staged.staging_dir, ec);
            std::filesystem::remove_all(dummy_target, ec);
        }
    }

    CoUninitialize();
    std::cout << "\nSummary: " << g_passed << " passed, " << g_failed << " failed.\n";
    return (g_failed == 0) ? 0 : 1;
}
