#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace hd2 {

struct Hd2UserSettings {
    bool found = false;
    int screen_w = 0;
    int screen_h = 0;
    bool fullscreen = false;
    bool borderless_fullscreen = false;
    bool hdr_enabled = false;
    float ui_brightness = 0.0f;
    float hud_scale = 1.0f;

    bool IsExclusiveFullscreen() const {
        return found && fullscreen && !borderless_fullscreen;
    }

    std::string Summary() const;
};

// Pure parser for Helldivers 2 user_settings.config (Stingray SJSON-like format).
// Safe, exception-free; sets `found = !content.empty()`.
Hd2UserSettings ParseHd2UserSettingsContent(std::string_view content);

// Reads user_settings.config and per-account saves\*_user_settings.config (where HD2 stores hud_scale)
// from a given Helldivers2 AppData directory without throwing.
Hd2UserSettings ReadHd2UserSettingsFromDir(const std::filesystem::path& hd2_dir);

// Reads %APPDATA%\Arrowhead\Helldivers2\user_settings.config (and saves\*_user_settings.config) safely without throwing.
// Returns default Hd2UserSettings with found=false if Helldivers 2 is not installed or unreadable.
Hd2UserSettings ReadHd2UserSettings();

}  // namespace hd2
