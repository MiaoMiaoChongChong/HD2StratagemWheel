#pragma once

#include "types.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>

namespace hd2 {

AppConfig DefaultConfig();
nlohmann::json ConfigToJson(const AppConfig& cfg);
void ConfigFromJson(const nlohmann::json& j, AppConfig& cfg);

bool LoadConfigFile(const std::filesystem::path& path, AppConfig& cfg, std::string& err_out);
bool SaveConfigFile(const std::filesystem::path& path, const AppConfig& cfg, std::string& err_out);

}  // namespace hd2
