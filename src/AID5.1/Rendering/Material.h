#pragma once

#include <array>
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

struct Material {
    PipelineKey pipeline;
    std::string albedo;
    std::array<float, 4> tint{1, 1, 1, 1};
    float lighting = 1;
    float uvScale = 1;
};

struct MaterialEntry {
    Material material;
    std::string path;
    std::string error;
};

class MaterialLibrary {
public:
    const MaterialEntry& Resolve(const std::string& path);
    void Clear() { m_entries.clear(); }

private:
    std::map<std::string, MaterialEntry> m_entries;
};
