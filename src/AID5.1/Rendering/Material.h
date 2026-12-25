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

std::filesystem::path LocateRenderAssets(const std::filesystem::path& projectRoot = ".");

enum class BlendMode { Opaque, Masked, Translucent };
inline constexpr const char* BlendModeNames[] = {"Opaque", "Masked", "Translucent"};

enum class SurfaceMap : size_t { Metallic, Roughness, Normal, Emissive, AmbientOcclusion, Opacity, Count };
inline constexpr size_t SurfaceMapCount = static_cast<size_t>(SurfaceMap::Count);
inline constexpr std::array<const char*, SurfaceMapCount> SurfaceMapKeys = {
    "metallicMap", "roughnessMap", "normalMap", "emissiveMap", "ambientOcclusionMap", "opacityMap"
};

struct PipelineKey {
    enum class Pass { Single, LayeredBase, Overlay };
    std::string shader; // Empty selects the built-in shader.
    BlendMode blendMode = BlendMode::Opaque;
    bool depthTest = true;
    bool depthWrite = true;
    Pass pass = Pass::Single;

    bool Blends() const { return blendMode == BlendMode::Translucent || pass == Pass::Overlay; }
    bool operator<(const PipelineKey& other) const {
        return std::tie(shader, blendMode, depthTest, depthWrite, pass) <
            std::tie(other.shader, other.blendMode, other.depthTest, other.depthWrite, other.pass);
    }
};

struct MaterialOverrides {
    std::optional<std::string> albedo;
    std::array<std::optional<std::string>, SurfaceMapCount> maps;
    std::optional<std::array<float, 4>> tint;
    std::optional<std::array<float, 3>> emissiveColor;
    std::optional<float> metallic, roughness, normalStrength, ambientOcclusion, opacity, opacityCutoff;
    std::optional<BlendMode> blendMode;
    std::optional<float> lighting, uvScale;
    std::map<std::string, float> scalars;
};

struct MaterialLayer {
    std::string materialAssetPath;
    float opacity = 0.5f;
    std::optional<MaterialOverrides> instance;
};

struct ShaderParameter {
    std::string name;
    size_t offset;
    float initial;
};

struct Material {
    PipelineKey pipeline;
    // Imported vertex colors are the base color only until a surface is assigned.
    bool useVertexColor = true;
    std::string albedo;
    std::array<std::string, SurfaceMapCount> maps;
    std::array<float, 4> tint{1, 1, 1, 1};
    std::array<float, 3> emissiveColor{};
    float metallic = 0, roughness = 0.5f, normalStrength = 1, ambientOcclusion = 1;
    float opacity = 1, opacityCutoff = 0.5f;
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
