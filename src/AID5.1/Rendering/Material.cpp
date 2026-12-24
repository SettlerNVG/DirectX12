#include "Material.h"
#include "../ThirdParty/nlohmann/json.hpp"
#include "../Profiling/Profiler.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>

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

void Apply(Material& material, const Json& json, const fs::path& directory, bool instance) {
    for (const auto& [key, value] : json.items()) {
        if (key == "base" && instance) continue;
        if (key == "tint") {
            if (!value.is_array() || value.size() != 4) throw std::runtime_error("Expected tint [r,g,b,a]");
            for (size_t i = 0; i < 4; ++i) material.tint[i] = Number(value[i], key, 1);
        } else if (key == "lighting") {
            material.lighting = Number(value, key, 1);
        } else if (key == "uvScale") {
            material.uvScale = Number(value, key, 128);
            if (material.uvScale <= 0) throw std::runtime_error("uvScale must be positive");
        } else if (key == "albedo") {
            material.albedo = value.is_null() ? "" : PathField(value, directory, key);
        } else if (key == "parameters") {
            if (!value.is_object()) throw std::runtime_error("Expected parameters object");
            for (const auto& [name, scalar] : value.items()) {
                if (name.empty() || name.size() > 64 || name.find('\0') != std::string::npos || !scalar.is_number())
                    throw std::runtime_error("Invalid scalar parameter " + name);
                const auto f = scalar.get<float>();
                if (!std::isfinite(f)) throw std::runtime_error("Non-finite parameter " + name);
                material.scalars[name] = f;
            }
        } else if (instance) {
            throw std::runtime_error("Instance cannot override " + key);
        } else if (key == "shader") {
            if (!value.is_string()) throw std::runtime_error("Expected shader name or path");
            const auto shader = value.get<std::string>();
            material.pipeline.shader = shader == "builtin" ? "" : PathField(value, directory, key);
        } else if (key == "blend" || key == "depthTest" || key == "depthWrite") {
            if (!value.is_boolean()) throw std::runtime_error(key + " must be boolean");
            if (key == "blend") material.pipeline.blend = value.get<bool>();
            if (key == "depthTest") material.pipeline.depthTest = value.get<bool>();
            if (key == "depthWrite") material.pipeline.depthWrite = value.get<bool>();
        } else {
            throw std::runtime_error("Unknown field " + key);
        }
    }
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
    } catch (const std::exception& e) {
        next.error = e.what();
        next.material = {};
    }
    entry = std::move(next);
}
}

void Material::ApplyOverrides(const MaterialOverrides& values) {
    if (values.albedo) albedo = *values.albedo;
    if (values.tint) tint = *values.tint;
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
