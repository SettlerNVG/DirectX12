#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

struct AssetVertex {
    std::array<float, 3> position{};
    std::array<float, 4> color{1, 1, 1, 1};
    std::array<float, 2> uv{};
    std::array<float, 3> normal{0, 1, 0};
};

// Project an unwrapped face along the axis where it has the largest area.
inline std::array<float, 2> ProjectFaceUV(const std::array<float, 3>& p, const std::array<float, 3>& normal) {
    const float x = std::abs(normal[0]), y = std::abs(normal[1]), z = std::abs(normal[2]);
    if (y > x && y > z) return {0.5f + p[0], 0.5f + (normal[1] > 0 ? p[2] : -p[2])};
    if (x > z) return {0.5f + (normal[0] > 0 ? p[2] : -p[2]), 0.5f - p[1]};
    return {0.5f + (normal[2] > 0 ? -p[0] : p[0]), 0.5f - p[1]};
}
struct MeshBounds {
    std::array<float, 3> minimum{}, maximum{};
};
struct MeshData {
    std::vector<AssetVertex> vertices;
    std::vector<uint32_t> indices;
    MeshBounds bounds{};
};
struct PickGeometry {
    std::vector<std::array<float, 3>> positions;
    std::vector<uint32_t> indices;
};
enum class TextureFormat { Rgba8, Bgra8, BC1, BC2, BC3, BC4, BC5, BC7 };
struct TextureMip { uint32_t width = 0, height = 0; size_t offset = 0, rowBytes = 0, rows = 0; };
struct TextureData {
    uint32_t width = 0, height = 0;
    TextureFormat format = TextureFormat::Rgba8;
    std::vector<uint8_t> bytes;
    std::vector<TextureMip> mips;
};
using AssetData = std::variant<MeshData, TextureData>;
enum class ResourceKind { Mesh, Texture };
enum class ResourceState { Queued, Loading, CpuReady, Uploading, Ready, Failed, Cancelled };

// Implementations retain upload memory until their GPU fence completes.
struct GpuAsset { virtual ~GpuAsset() = default; virtual bool IsReady() const = 0; };
class ResourceUploader {
public:
    virtual ~ResourceUploader() = default;
    virtual std::shared_ptr<GpuAsset> Upload(const AssetData& data) = 0;
};
struct ResourceRecord {
    std::string path;
    ResourceKind kind = ResourceKind::Mesh;
    ResourceState state = ResourceState::Queued; // Written/read only by the main thread.
    std::string error;
    std::shared_ptr<GpuAsset> gpu;
    std::optional<MeshBounds> bounds;
    std::unique_ptr<const PickGeometry> pickGeometry;
};
using ResourceHandle = std::shared_ptr<ResourceRecord>;
using CancelCheck = std::function<bool()>;

AssetData LoadAssetData(const std::string& path, ResourceKind kind, const CancelCheck& cancelled = {});
size_t AssetDataBytes(const AssetData& data);
const char* ResourceStateName(ResourceState state);
