#pragma once

#include "types.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace hd2 {

struct Hd2OpenBinding {
    UINT vk = 0;
    OpenKeyBehavior behavior = OpenKeyBehavior::Hold;

    bool operator==(const Hd2OpenBinding&) const = default;
};

struct Hd2InputSettings {
    bool file_found = false;             // True if an input_settings.config file was located & parsed
    std::wstring source_path;            // Full path of the selected input_settings.config (if found)

    // Effective in-game bindings: Helldivers 2 factory defaults (LCtrl Hold + W/S/A/D),
    // overlaid with any overrides parsed from input_settings.config.
    UINT open_key_vk = VK_LCONTROL;
    OpenKeyBehavior open_key_behavior = OpenKeyBehavior::Hold;
    bool open_key_from_file = false;
    std::vector<Hd2OpenBinding> open_bindings;

    UINT dir_up_vk = 'W';
    UINT dir_down_vk = 'S';
    UINT dir_left_vk = 'A';
    UINT dir_right_vk = 'D';
    bool dir_up_from_file = false;
    bool dir_down_from_file = false;
    bool dir_left_from_file = false;
    bool dir_right_from_file = false;
    std::array<std::vector<UINT>, 4> dir_candidates_vk;  // [Up, Down, Left, Right]

    GamepadButton gamepad_open_button = GamepadButton::LB;
    OpenKeyBehavior gamepad_open_behavior = OpenKeyBehavior::Hold;
    bool gamepad_open_from_file = false;

    DirectionKeyPreset EffectiveDirectionPreset() const noexcept {
        if (dir_up_vk == VK_UP && dir_down_vk == VK_DOWN &&
            dir_left_vk == VK_LEFT && dir_right_vk == VK_RIGHT) {
            return DirectionKeyPreset::Arrows;
        }
        if (dir_up_vk == 'W' && dir_down_vk == 'S' &&
            dir_left_vk == 'A' && dir_right_vk == 'D') {
            return DirectionKeyPreset::Wasd;
        }
        return DirectionKeyPreset::Custom;
    }

    bool AnyDirectionsFromFile() const noexcept {
        return dir_up_from_file || dir_down_from_file || dir_left_from_file || dir_right_from_file;
    }

    bool operator==(const Hd2InputSettings& o) const {
        return file_found == o.file_found &&
               open_key_vk == o.open_key_vk &&
               open_key_behavior == o.open_key_behavior &&
               open_key_from_file == o.open_key_from_file &&
               open_bindings == o.open_bindings &&
               dir_up_vk == o.dir_up_vk &&
               dir_down_vk == o.dir_down_vk &&
               dir_left_vk == o.dir_left_vk &&
               dir_right_vk == o.dir_right_vk &&
               dir_up_from_file == o.dir_up_from_file &&
               dir_down_from_file == o.dir_down_from_file &&
               dir_left_from_file == o.dir_left_from_file &&
               dir_right_from_file == o.dir_right_from_file &&
               dir_candidates_vk == o.dir_candidates_vk &&
               gamepad_open_button == o.gamepad_open_button &&
               gamepad_open_behavior == o.gamepad_open_behavior &&
               gamepad_open_from_file == o.gamepad_open_from_file;
    }
    bool operator!=(const Hd2InputSettings& o) const { return !(*this == o); }
};

struct Hd2UserSettings {
    bool found = false;
    int screen_w = 0;
    int screen_h = 0;
    bool fullscreen = false;
    bool borderless_fullscreen = false;
    bool hdr_enabled = false;
    float ui_brightness = 0.0f;
    float hud_scale = 1.0f;

    Hd2InputSettings input{};

    bool IsExclusiveFullscreen() const {
        return found && fullscreen && !borderless_fullscreen;
    }

    // True when either user_settings.config or input_settings.config is present,
    // meaning Helldivers 2 is installed and effective bindings (defaults + overrides) are known.
    bool HasKeybindInfo() const {
        return found || input.file_found;
    }

    std::string Summary() const;
    std::string KeybindSummary(UiLanguage lang = UiLanguage::ZhCn) const;
};

struct Hd2ConfigMismatch {
    bool open_key_mismatch = false;
    bool open_behavior_mismatch = false;
    bool directions_mismatch = false;
    bool hdr_mismatch = false;

    bool AnyKeybindMismatch() const noexcept {
        return open_key_mismatch || open_behavior_mismatch || directions_mismatch;
    }
    bool Any() const noexcept {
        return AnyKeybindMismatch() || hdr_mismatch;
    }
};

// Resolves configured CaptureBackend (Auto / GdiSafe / WgcHdr) against HD2's user_settings.config.
// Auto enables WgcHdr only when HD2 hdr_enabled is true (FastScreenCapturer still stays on zero-GPU
// GDI when Windows monitor HDR is off).
CaptureBackend ResolveEffectiveCaptureBackend(CaptureBackend configured, const Hd2UserSettings& hd2_settings) noexcept;

// Pure parser for Helldivers 2 user_settings.config (Stingray SJSON-like format).
// Safe, exception-free; sets `found = !content.empty()`.
Hd2UserSettings ParseHd2UserSettingsContent(std::string_view content);

// Pure parser for Helldivers 2 input_settings.config (Stingray SJSON-like format).
// Starts from HD2 built-in defaults (LCtrl Hold + W/S/A/D) and overlays any overrides present in content.
Hd2InputSettings ParseHd2InputSettingsContent(std::string_view content);

// Pure parser for Steam config\loginusers.vdf to extract the MostRecent Steam3 AccountID (0 if unavailable).
uint32_t ParseSteamMostRecentAccountId(std::string_view vdf_content);

// Compares plugin AppConfig against detected HD2 settings to detect mismatches.
Hd2ConfigMismatch ComputeHd2ConfigMismatch(const AppConfig& cfg, const Hd2UserSettings& hd2_settings);

// Applies detected HD2 keybinds and/or HDR capture mode to AppConfig.
// Returns true if any AppConfig field changed.
bool ApplyHd2SettingsToConfig(AppConfig& cfg,
                              const Hd2UserSettings& hd2_settings,
                              bool sync_keybinds = true,
                              bool sync_hdr = true,
                              bool sync_gamepad = true);

// Readable short VK name for logs/summaries (e.g. "LCtrl", "Up", "W", "Mouse X1").
std::string FormatVkShortName(UINT vk, UiLanguage lang = UiLanguage::ZhCn);

// Reads user_settings.config, per-account saves\*_user_settings.config, and input_settings.config
// from given Helldivers2 AppData and Steam root directories without throwing.
Hd2UserSettings ReadHd2UserSettingsFromDirs(const std::filesystem::path& hd2_dir,
                                            const std::vector<std::filesystem::path>& steam_roots);

// Reads user_settings.config, per-account saves\*_user_settings.config, and local saves\*input_settings.config
// from a given Helldivers2 AppData directory without throwing.
Hd2UserSettings ReadHd2UserSettingsFromDir(const std::filesystem::path& hd2_dir);

// Reads %APPDATA%\Arrowhead\Helldivers2\user_settings.config, saves\*, and Steam userdata input_settings.config
// safely without throwing.
Hd2UserSettings ReadHd2UserSettings();

}  // namespace hd2
