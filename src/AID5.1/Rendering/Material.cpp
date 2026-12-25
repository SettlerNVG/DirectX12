#include "MaterialJson.h"
#include "../Profiling/Profiler.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#ifdef _WIN32
#include <Windows.h>
#endif

namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

Json Read(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) throw std::runtime_error("Cannot open " + path.u8string());
    const auto length = stream.tellg();
    if (length <= 0 || length > 65536) throw std::runtime_error("Expected 1..65536 bytes");
    std::string text(static_cast<size_t>(length), '\0');
    stream.seekg(0);
    if (!stream.read(text.data(), static_cast<std::streamsize>(text.size())))
        throw std::runtime_error("Cannot read " + path.u8string());
    auto json = Json::parse(text, [](int depth, Json::parse_event_t, Json&) {
        if (depth > 4) throw std::runtime_error("Too many nested material fields");
        return true;
    });
    if (!json.is_object()) throw std::runtime_error("Expected a material object");
    return json;
}

std::string PathField(const Json& value, const fs::path& directory, const std::string& field) {
    if (!value.is_string()) throw std::runtime_error("Expected path in " + field);
    const auto path = value.get<std::string>();
    if (path.empty() || path.find('\0') != std::string::npos)
        throw std::runtime_error("Invalid path in " + field);
    return fs::absolute(directory / fs::u8path(path)).lexically_normal().u8string();
}

float Number(const Json& value, const std::string& field, float upper) {
    if (!value.is_number()) throw std::runtime_error(field + " must be a number");
    const double n = value.get<double>();
    if (!std::isfinite(n) || n < 0 || n > upper)
        throw std::runtime_error(field + " outside allowed range");
    return static_cast<float>(n);
}

template<size_t N>
std::array<float, N> ReadColor(const Json& value, const std::string& field, float upper) {
    if (!value.is_array() || value.size() != N) throw std::runtime_error("Invalid color in " + field);
    std::array<float, N> color{};
    for (size_t i = 0; i < N; ++i) color[i] = Number(value[i], field, upper);
    return color;
}

BlendMode ReadBlendMode(const Json& value) {
    auto mode = value.get<std::string>();
    std::transform(mode.begin(), mode.end(), mode.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    if (mode == "opaque") return BlendMode::Opaque;
    if (mode == "masked") return BlendMode::Masked;
    if (mode == "translucent") return BlendMode::Translucent;
    throw std::runtime_error("Unknown blend mode: " + mode);
}

MaterialOverrides ReadValues(const Json& json, const fs::path& directory, bool asset) {
    if (!json.is_object()) throw std::runtime_error("Expected a material instance");
    MaterialOverrides values;
    for (const auto& [key, value] : json.items()) {
        if (key == "tint" || key == "baseColor") {
            if (key == "baseColor" && value.size() == 3) {
                const auto color = ReadColor<3>(value, key, 1);
                values.tint = std::array<float, 4>{color[0], color[1], color[2], 1};
            } else values.tint = ReadColor<4>(value, key, 1);
        } else if (key == "emissiveColor") {
            values.emissiveColor = ReadColor<3>(value, key, 65504);
        } else if (key == "metallic") values.metallic = Number(value, key, 1);
        else if (key == "roughness") values.roughness = Number(value, key, 1);
        else if (key == "normalStrength") values.normalStrength = Number(value, key, 2);
        else if (key == "ambientOcclusion") values.ambientOcclusion = Number(value, key, 1);
        else if (key == "opacity") values.opacity = Number(value, key, 1);
        else if (key == "opacityCutoff") values.opacityCutoff = Number(value, key, 1);
        else if (key == "blendMode") values.blendMode = ReadBlendMode(value);
        else if (key == "lighting") values.lighting = Number(value, key, 1);
        else if (key == "uvScale") {
            values.uvScale = Number(value, key, 128);
            if (*values.uvScale <= 0) throw std::runtime_error("uvScale must be positive");
        } else if (key == "parameters") {
            if (!value.is_object()) throw std::runtime_error("Expected parameters object");
            for (const auto& [name, scalar] : value.items()) {
                if (name.empty() || name.size() > 64 || name.find('\0') != std::string::npos || !scalar.is_number())
                    throw std::runtime_error("Invalid scalar parameter " + name);
                const auto f = scalar.get<float>();
                if (!std::isfinite(f)) throw std::runtime_error("Non-finite parameter " + name);
                values.scalars[name] = f;
            }
        } else if (asset && (key == "base" || key == "shader" || key == "blend" ||
                   key == "depthTest" || key == "depthWrite")) {
            continue;
        } else {
            const auto map = std::find(SurfaceMapKeys.begin(), SurfaceMapKeys.end(), key);
            const bool clear = value.is_null() || (!asset && value.is_string() && value.empty());
            if (key == "albedo" || key == "baseColorMap")
                values.albedo = clear ? "" : PathField(value, directory, key);
            else if (map != SurfaceMapKeys.end())
                values.maps[map - SurfaceMapKeys.begin()] = clear ? "" : PathField(value, directory, key);
            else throw std::runtime_error("Unknown field " + key);
        }
    }
    return values;
}

void Apply(Material& material, const Json& json, const fs::path& directory, bool instance) {
    if (instance && (json.contains("shader") || json.contains("blend") ||
        json.contains("depthTest") || json.contains("depthWrite")))
        throw std::runtime_error("An instance cannot replace the shader or depth state");
    if (json.contains("shader")) {
        const auto& shader = json.at("shader");
        material.pipeline.shader = shader == "builtin" ? "" : PathField(shader, directory, "shader");
    }
    if (json.contains("blend")) {
        if (json.contains("blendMode")) throw std::runtime_error("Use either blend or blendMode");
        material.pipeline.blendMode = json.at("blend").get<bool>() ? BlendMode::Translucent : BlendMode::Opaque;
    }
    if (json.contains("depthTest")) material.pipeline.depthTest = json.at("depthTest").get<bool>();
    material.ApplyOverrides(ReadValues(json, directory, true));
    if (json.contains("depthWrite")) material.pipeline.depthWrite = json.at("depthWrite").get<bool>();
}

fs::file_time_type Timestamp(const fs::path& path) {
    std::error_code ec;
    return fs::last_write_time(path, ec);
}

void Load(MaterialEntry& entry, const fs::path& path, size_t depth) {
    if (depth >= 32) throw std::runtime_error("Material inheritance exceeds 32 levels");
    const auto file = fs::absolute(path).lexically_normal();
    for (const auto& dependency : entry.dependencies)
        if (dependency.first == file) throw std::runtime_error("Material cycle at " + file.u8string());
    entry.dependencies.emplace_back(file, Timestamp(file));
    try {
        const auto json = Read(file);
        const bool instance = json.contains("base");
        if (instance) {
            Load(entry, fs::u8path(PathField(json.at("base"), file.parent_path(), "base")), depth + 1);
        } else if (!json.contains("shader")) {
            throw std::runtime_error("Missing shader");
        }
        Apply(entry.material, json, file.parent_path(), instance);
        if (!entry.material.pipeline.depthTest && entry.material.pipeline.depthWrite)
            throw std::runtime_error("depthWrite requires depthTest");
    } catch (const std::exception& e) {
        throw std::runtime_error(file.u8string() + ": " + e.what());
    }
}

void ReadEntry(MaterialEntry& entry) {
    ZoneScopedN("Material.Load");
    MaterialEntry next;
    next.path = entry.path;
    try {
        Load(next, fs::u8path(next.path), 0);
        next.material.useVertexColor = false;
    } catch (const std::exception& e) {
        next.error = e.what();
        next.material = {};
    }
    entry = std::move(next);
}
}

std::filesystem::path LocateRenderAssets(const std::filesystem::path& projectRoot) {
    const auto root = fs::absolute(projectRoot).lexically_normal();
    const auto assets = root / "Assets";
    for (const auto& candidate : {assets, root / "src/AID5.1/Assets"}) {
        std::error_code error;
        if (fs::is_directory(candidate / "Materials", error)) return candidate;
    }
#ifdef _WIN32
    std::wstring executable(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (length && length < executable.size()) {
        executable.resize(length);
        return fs::path(executable).parent_path() / "Assets";
    }
#endif
    return assets;
}

MaterialOverrides ReadMaterialOverrides(const nlohmann::json& data, const std::filesystem::path& directory) {
    return ReadValues(data, directory, false);
}

nlohmann::json WriteMaterialOverrides(const MaterialOverrides& values) {
    auto data = nlohmann::json::object();
    if (values.tint) data["tint"] = *values.tint;
    if (values.albedo) data["albedo"] = *values.albedo;
    if (values.metallic) data["metallic"] = *values.metallic;
    if (values.roughness) data["roughness"] = *values.roughness;
    if (values.normalStrength) data["normalStrength"] = *values.normalStrength;
    if (values.emissiveColor) data["emissiveColor"] = *values.emissiveColor;
    if (values.ambientOcclusion) data["ambientOcclusion"] = *values.ambientOcclusion;
    if (values.opacity) data["opacity"] = *values.opacity;
    if (values.opacityCutoff) data["opacityCutoff"] = *values.opacityCutoff;
    if (values.blendMode) data["blendMode"] = BlendModeNames[static_cast<size_t>(*values.blendMode)];
    for (size_t i = 0; i < SurfaceMapCount; ++i) {
        if (values.maps[i]) data[SurfaceMapKeys[i]] = *values.maps[i];
    }
    if (values.lighting) data["lighting"] = *values.lighting;
    if (values.uvScale) data["uvScale"] = *values.uvScale;
    if (!values.scalars.empty()) data["parameters"] = values.scalars;
    return data;
}

void Material::ApplyOverrides(const MaterialOverrides& values) {
    if (values.albedo) albedo = *values.albedo;
    if (values.tint) {
        tint = *values.tint;
        useVertexColor = false;
    }
    if (values.blendMode) {
        pipeline.blendMode = *values.blendMode;
        pipeline.depthWrite = pipeline.depthTest && *values.blendMode != BlendMode::Translucent;
    }
    for (size_t i = 0; i < SurfaceMapCount; ++i) {
        if (values.maps[i]) maps[i] = *values.maps[i];
    }
    // A newly connected map should be visible without also having to raise a zero multiplier.
    const auto& metalMap = values.maps[static_cast<size_t>(SurfaceMap::Metallic)];
    if (values.metallic) metallic = *values.metallic;
    else if (metalMap && !metalMap->empty() && metallic == 0) metallic = 1;
    if (values.roughness) roughness = *values.roughness;
    if (values.normalStrength) normalStrength = *values.normalStrength;
    const auto& emissionMap = values.maps[static_cast<size_t>(SurfaceMap::Emissive)];
    if (values.emissiveColor) emissiveColor = *values.emissiveColor;
    else if (emissionMap && !emissionMap->empty() && emissiveColor == std::array<float, 3>{})
        emissiveColor = {1, 1, 1};
    if (values.ambientOcclusion) ambientOcclusion = *values.ambientOcclusion;
    if (values.opacity) opacity = *values.opacity;
    if (values.opacityCutoff) opacityCutoff = *values.opacityCutoff;
    if (values.lighting) lighting = *values.lighting;
    if (values.uvScale) uvScale = *values.uvScale;
    for (const auto& [name, value] : values.scalars) scalars[name] = value;
}

void Material::FillDefaults(const std::vector<ShaderParameter>& parameters) {
    for (const auto& param : parameters) scalars.try_emplace(param.name, param.initial);
}

const MaterialEntry& MaterialLibrary::Resolve(const std::string& path) {
    auto [it, inserted] = m_entries.try_emplace(path);
    if (inserted && !path.empty()) {
        it->second.path = path;
        ReadEntry(it->second);
    }
    return it->second;
}

bool MaterialLibrary::ReloadChanged() {
    bool changed = false;
    for (auto& [path, entry] : m_entries) {
        const bool dirty = std::any_of(entry.dependencies.begin(), entry.dependencies.end(),
            [](const auto& dep) { return Timestamp(dep.first) != dep.second; });
        if (dirty) {
            ReadEntry(entry);
            changed = true;
        }
    }
    return changed;
}
