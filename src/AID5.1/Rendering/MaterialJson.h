#pragma once

#include "Material.h"
#include "../ThirdParty/nlohmann/json.hpp"

MaterialOverrides ReadMaterialOverrides(const nlohmann::json& data, const std::filesystem::path& directory);
nlohmann::json WriteMaterialOverrides(const MaterialOverrides& values);
