#pragma once

#include "stratagem_db.hpp"
#include "types.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <string_view>

namespace hd2 {

struct LoadoutShareDecodeResult {
    bool ok = false;
    std::string name;
    std::array<std::string, 4> slots{};
    int valid_slot_count = 0;
    int skipped_unknown = 0;
    int skipped_mission = 0;
    int skipped_duplicate = 0;
    std::string error;
};

struct LoadoutShareBatchDecodeResult {
    bool ok = false;
    std::vector<LoadoutShareDecodeResult> items;
    int skipped_invalid = 0;
    std::string error;
};

AppConfig DefaultConfig();
void EnsureProfilesInitialized(AppConfig& cfg);
void SyncActiveFieldsToProfile(AppConfig& cfg);
bool SwitchActiveProfile(AppConfig& cfg, const std::string& profile_id);
std::string CreateProfileFromActive(AppConfig& cfg, const std::string& name);
bool RenameProfile(AppConfig& cfg, const std::string& profile_id, const std::string& new_name);
bool DeleteProfile(AppConfig& cfg, const std::string& profile_id);

void EnsureLoadoutPresetsInitialized(AppConfig& cfg);
const LoadoutPreset* GetActiveLoadoutPreset(const AppConfig& cfg);
std::string CreateLoadoutPreset(AppConfig& cfg, const std::string& name, const std::array<std::string, 4>& slots);
bool SwitchActiveLoadoutPreset(AppConfig& cfg, const std::string& preset_id);
bool RenameLoadoutPreset(AppConfig& cfg, const std::string& preset_id, const std::string& new_name);
bool UpdateLoadoutPresetSlots(AppConfig& cfg, const std::string& preset_id, const std::array<std::string, 4>& slots);
bool DeleteLoadoutPreset(AppConfig& cfg, const std::string& preset_id);
int DeleteLoadoutPresets(AppConfig& cfg, const std::vector<std::string>& preset_ids);

std::string EncodeLoadoutShareCode(const LoadoutPreset& preset);
std::string EncodeLoadoutShareCodes(const std::vector<const LoadoutPreset*>& presets, int* out_skipped_empty = nullptr);
LoadoutShareDecodeResult DecodeLoadoutShareCode(std::string_view raw_text,
                                                const StratagemDatabase* db = nullptr);
LoadoutShareBatchDecodeResult DecodeLoadoutShareCodes(std::string_view raw_text,
                                                      const StratagemDatabase* db = nullptr);

nlohmann::json ConfigToJson(const AppConfig& cfg);
void ConfigFromJson(const nlohmann::json& j, AppConfig& cfg);

bool LoadConfigFile(const std::filesystem::path& path,
                    AppConfig& cfg,
                    std::string& err_out,
                    bool* out_file_missing = nullptr);
bool SaveConfigFile(const std::filesystem::path& path, const AppConfig& cfg, std::string& err_out);

}  // namespace hd2
