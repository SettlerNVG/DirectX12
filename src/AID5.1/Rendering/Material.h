#pragma once

#include <array>
#include <cstddef>
#include <utility>
#include <filesystem>
#include <optional>
#include <vector>
#include <map>
#include <string>
#include <tuple>

struct PipelineKey {
    std::string shader; // Empty selects the built-in shader.
    bool blend = false;
    bool depthTest = true;
    bool depthWrite = true;

    bool operator<(const PipelineKey& other) const {
        return std::tie(shader, blend, depthTest, depthWrite) <
            std::tie(other.shader, other.blend, other.depthTest, other.depthWrite);
    }
};

struct MaterialOverrides {
    std::optional<std::string> albedo;
    std::optional<std::array<float, 4>> tint;
    std::optional<float> lighting, uvScale;
    std::map<std::string, float> scalars;
};

struct ShaderParameter {
    std::string name;
    size_t offset;
    float initial;
};

struct Material {
    PipelineKey pipeline;
    std::string albedo;
    std::array<float, 4> tint{1, 1, 1, 1};
    float lighting = 1;
    float uvScale = 1;
    std::map<std::string, float> scalars;
    void ApplyOverrides(const MaterialOverrides& values);
    void FillDefaults(const std::vector<ShaderParameter>& parameters);
};

struct MaterialEntry {
    Material material;
    std::string path;
    std::string error;
    std::vector<std::pair<std::filesystem::path, std::filesystem::file_time_type>> dependencies;
};

class MaterialLibrary {
public:
    const MaterialEntry& Resolve(const std::string& path);
    void Clear() { m_entries.clear(); }
    bool ReloadChanged();

private:
    std::map<std::string, MaterialEntry> m_entries;
};
