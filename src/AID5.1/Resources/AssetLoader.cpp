#include "AssetData.h"
#include "../Profiling/Profiler.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_WINDOWS_UTF8
#define STBI_MAX_DIMENSIONS 8192
#include "../ThirdParty/stb/stb_image.h"

namespace {
constexpr size_t MaxAssetBytes = 64 * 1024 * 1024;
void CheckCancelled(const CancelCheck& cancelled) {
    if (cancelled && cancelled()) throw std::runtime_error("Load cancelled");
}
std::vector<uint8_t> ReadFile(const std::string& path, const CancelCheck& cancelled) {
    ZoneScopedN("Resource.ReadFile");
    std::ifstream file(std::filesystem::u8path(path), std::ios::binary | std::ios::ate);
    if (!file) throw std::runtime_error("Cannot open file: " + path);
    const auto length = file.tellg();
    if (length <= 0 || static_cast<uint64_t>(length) > MaxAssetBytes) throw std::runtime_error("Empty file or file exceeds 64 MiB limit");
    std::vector<uint8_t> bytes(static_cast<size_t>(length));
    file.seekg(0);
    for (size_t offset = 0; offset < bytes.size();) {
        CheckCancelled(cancelled);
        const size_t count = (std::min)(size_t{64 * 1024}, bytes.size() - offset);
        if (!file.read(reinterpret_cast<char*>(bytes.data() + offset), static_cast<std::streamsize>(count)))
            throw std::runtime_error("File changed or read failed");
        offset += count;
    }
    return bytes;
}
void ValidateMesh(MeshData& mesh) {
    if (mesh.vertices.empty() || mesh.indices.empty() || mesh.indices.size() % 3) throw std::runtime_error("Mesh has no valid triangles");
    if (mesh.vertices.size() > 1000000 || mesh.indices.size() > 8000000 ||
        mesh.vertices.size() * sizeof(AssetVertex) + mesh.indices.size() * sizeof(uint32_t) > MaxAssetBytes)
        throw std::runtime_error("Mesh exceeds memory limit");
    mesh.bounds.minimum = mesh.bounds.maximum = mesh.vertices.front().position;
    for (const auto& v : mesh.vertices) {
        for (size_t axis = 0; axis < v.position.size(); ++axis) {
            const float x = v.position[axis];
            if (!std::isfinite(x)) throw std::runtime_error("Non-finite vertex");
            mesh.bounds.minimum[axis] = std::min(mesh.bounds.minimum[axis], x);
            mesh.bounds.maximum[axis] = std::max(mesh.bounds.maximum[axis], x);
        }
        for (float x : v.color) if (!std::isfinite(x)) throw std::runtime_error("Non-finite vertex color");
        for (float x : v.normal) if (!std::isfinite(x)) throw std::runtime_error("Non-finite normal");
        for (float x : v.uv) if (!std::isfinite(x)) throw std::runtime_error("Non-finite UV");
    }
    for (uint32_t index : mesh.indices) if (index >= mesh.vertices.size()) throw std::runtime_error("Mesh index out of bounds");
}
MeshData LoadTextMesh(const std::vector<uint8_t>& bytes, const CancelCheck& cancelled) {
    ZoneScopedN("Resource.ParseMeshTXT");
    std::istringstream input(std::string(bytes.begin(), bytes.end()));
    MeshData mesh;
    std::string line;
    size_t vertices = 0, triangles = 0, lines = 0;
    enum class Section { Header, Vertices, Indices } section = Section::Header;
    while (std::getline(input, line)) {
        if (++lines % 256 == 0) CheckCancelled(cancelled);
        if (line.find("VertexCount:") != std::string::npos) {
            std::istringstream header(line); std::string label;
            if (!(header >> label >> vertices) || !vertices || vertices > 1000000) throw std::runtime_error("Invalid vertex count");
            mesh.vertices.reserve(vertices); continue;
        }
        if (line.find("TriangleCount:") != std::string::npos) {
            std::istringstream header(line); std::string label;
            if (!(header >> label >> triangles) || !triangles || triangles > 2000000) throw std::runtime_error("Invalid triangle count");
            mesh.indices.reserve(triangles * 3); continue;
        }
        if (line.find("VertexList") != std::string::npos) { section = Section::Vertices; continue; }
        if (line.find("TriangleList") != std::string::npos) { section = Section::Indices; continue; }
        if (line.find('{') != std::string::npos || line.find('}') != std::string::npos || line.find_first_not_of(" \t\r") == std::string::npos) continue;
        std::istringstream row(line);
        if (section == Section::Vertices) {
            AssetVertex v;
            if (!(row >> v.position[0] >> v.position[1] >> v.position[2] >> v.normal[0] >> v.normal[1] >> v.normal[2])) throw std::runtime_error("Malformed vertex");
            if (mesh.vertices.size() >= vertices) throw std::runtime_error("Too many vertices");
            // A neutral preview color keeps the untextured models readable under the studio lights.
            v.color = {0.65f, 0.68f, 0.72f, 1.0f};
            // Textbook meshes store normals but no UVs. Use the dominant axis on each side.
            v.uv = ProjectFaceUV({v.position[0] * 0.1f, v.position[1] * 0.1f, v.position[2] * 0.1f}, v.normal);
            mesh.vertices.push_back(v);
        } else if (section == Section::Indices) {
            uint32_t a, b, c;
            if (!(row >> a >> b >> c) || mesh.indices.size() >= triangles * 3) throw std::runtime_error("Malformed triangle");
            mesh.indices.insert(mesh.indices.end(), {a, b, c});
        }
    }
    if (mesh.vertices.size() != vertices || mesh.indices.size() != triangles * 3) throw std::runtime_error("Truncated mesh");
    ValidateMesh(mesh); return mesh;
}
size_t ObjIndex(const std::string& token, size_t size) {
    size_t consumed = 0;
    const int64_t raw = std::stoll(token, &consumed);
    if (consumed != token.size() || raw == 0 || size > 1000000) throw std::runtime_error("Invalid OBJ index");
    const int64_t index = raw > 0 ? raw - 1 : static_cast<int64_t>(size) + raw;
    if (index < 0 || static_cast<uint64_t>(index) >= size) throw std::runtime_error("OBJ index out of bounds");
    return static_cast<size_t>(index);
}
MeshData LoadObj(const std::vector<uint8_t>& bytes, const CancelCheck& cancelled) {
    ZoneScopedN("Resource.ParseMeshOBJ");
    std::istringstream input(std::string(bytes.begin(), bytes.end()));
    std::vector<AssetVertex> positions;
    std::vector<std::array<float, 3>> normals;
    std::vector<std::array<float, 2>> uvs;
    MeshData mesh; std::string line; size_t lines = 0;
    while (std::getline(input, line)) {
        if (++lines % 256 == 0) CheckCancelled(cancelled);
        std::istringstream row(line); std::string type; row >> type;
        if (type == "v" || type == "vn") {
            std::array<float, 3> value{};
            if (!(row >> value[0] >> value[1] >> value[2])) throw std::runtime_error("Malformed OBJ vector");
            if (type == "v") {
                if (positions.size() >= 1000000) throw std::runtime_error("OBJ exceeds vertex limit");
                AssetVertex vertex;
                vertex.position = value;
                vertex.normal = {};
                std::array<float, 3> color{};
                // OBJ files may append normalized RGB after XYZ. A standalone W still uses white.
                if (row >> color[0] >> color[1] >> color[2]) {
                    for (size_t i = 0; i < color.size(); ++i) vertex.color[i] = std::clamp(color[i], 0.0f, 1.0f);
                }
                positions.push_back(vertex);
            } else {
                if (normals.size() >= 1000000) throw std::runtime_error("OBJ exceeds normal limit");
                normals.push_back(value);
            }
        } else if (type == "vt") {
            std::array<float, 2> value{};
            if (!(row >> value[0] >> value[1])) throw std::runtime_error("Malformed OBJ UV");
            if (uvs.size() >= 1000000) throw std::runtime_error("OBJ exceeds UV limit");
            uvs.push_back(value);
        } else if (type == "f") {
            std::vector<uint32_t> face, missingUvs;
            std::string token;
            while (row >> token) {
                if (token[0] == '#') break;
                if (face.size() >= 1024 || mesh.vertices.size() >= 1000000) throw std::runtime_error("OBJ face or mesh exceeds limit");
                const auto slash = token.find('/');
                const auto second = slash == std::string::npos ? slash : token.find('/', slash + 1);
                AssetVertex v = positions.at(ObjIndex(token.substr(0, slash), positions.size()));
                bool hasUv = false;
                if (slash != std::string::npos) {
                    const auto uv = token.substr(slash + 1, second == std::string::npos ? second : second - slash - 1);
                    if (!uv.empty()) {
                        v.uv = uvs.at(ObjIndex(uv, uvs.size()));
                        hasUv = true;
                    }
                    if (second != std::string::npos && second + 1 < token.size()) v.normal = normals.at(ObjIndex(token.substr(second + 1), normals.size()));
                }
                const auto index = static_cast<uint32_t>(mesh.vertices.size());
                if (!hasUv) missingUvs.push_back(index);
                face.push_back(index);
                mesh.vertices.push_back(v);
            }
            if (face.size() < 3) throw std::runtime_error("OBJ face has fewer than three vertices");
            if (!missingUvs.empty()) {
                std::array<float, 3> normal{};
                for (size_t i = 0; i < face.size(); ++i) {
                    const auto& a = mesh.vertices[face[i]].position;
                    const auto& b = mesh.vertices[face[(i + 1) % face.size()]].position;
                    normal[0] += (a[1] - b[1]) * (a[2] + b[2]);
                    normal[1] += (a[2] - b[2]) * (a[0] + b[0]);
                    normal[2] += (a[0] - b[0]) * (a[1] + b[1]);
                }
                for (const auto index : missingUvs) {
                    auto& vertex = mesh.vertices[index];
                    vertex.uv = ProjectFaceUV(vertex.position, normal);
                }
            }
            for (size_t i = 1; i + 1 < face.size(); ++i) mesh.indices.insert(mesh.indices.end(), {face[0], face[i], face[i + 1]});
        }
    }
    ValidateMesh(mesh); return mesh;
}
uint32_t U32(const std::vector<uint8_t>& bytes, size_t offset) {
    if (offset + 4 > bytes.size()) throw std::runtime_error("Truncated DDS header");
    return uint32_t(bytes[offset]) | (uint32_t(bytes[offset + 1]) << 8) | (uint32_t(bytes[offset + 2]) << 16) | (uint32_t(bytes[offset + 3]) << 24);
}
TextureData LoadDds(std::vector<uint8_t> bytes) {
    ZoneScopedN("Resource.ParseDDS");
    if (bytes.size() < 128 || U32(bytes, 0) != 0x20534444 || U32(bytes, 4) != 124 || U32(bytes, 76) != 32) throw std::runtime_error("Invalid DDS header");
    TextureData result; result.height = U32(bytes, 12); result.width = U32(bytes, 16);
    if (!result.width || !result.height || result.width > 8192 || result.height > 8192 || U32(bytes, 24) > 1 || (U32(bytes, 112) & 0x20FE00))
        throw std::runtime_error("Only bounded 2D DDS textures are supported");
    size_t offset = 128, blockBytes = 0;
    const auto fourcc = U32(bytes, 84);
    if (fourcc == 0x31545844) { result.format = TextureFormat::BC1; blockBytes = 8; }
    else if (fourcc == 0x33545844) { result.format = TextureFormat::BC2; blockBytes = 16; }
    else if (fourcc == 0x35545844) { result.format = TextureFormat::BC3; blockBytes = 16; }
    else if (fourcc == 0x31495441 || fourcc == 0x55344342) { result.format = TextureFormat::BC4; blockBytes = 8; }
    else if (fourcc == 0x32495441 || fourcc == 0x55354342) { result.format = TextureFormat::BC5; blockBytes = 16; }
    else if (fourcc == 0x30315844) {
        if (bytes.size() < 148 || U32(bytes, 132) != 3 || U32(bytes, 140) != 1 || (U32(bytes, 136) & 4)) throw std::runtime_error("Unsupported DDS DX10 dimension");
        const auto format = U32(bytes, 128); offset = 148;
        switch (format) {
            // The material slot determines color space. Keep the underlying samples linear.
            case 28: case 29: result.format = TextureFormat::Rgba8; break;
            case 87: case 91: result.format = TextureFormat::Bgra8; break;
            case 71: case 72: result.format = TextureFormat::BC1; blockBytes = 8; break;
            case 74: case 75: result.format = TextureFormat::BC2; blockBytes = 16; break;
            case 77: case 78: result.format = TextureFormat::BC3; blockBytes = 16; break;
            case 80: result.format = TextureFormat::BC4; blockBytes = 8; break;
            case 83: result.format = TextureFormat::BC5; blockBytes = 16; break;
            case 98: case 99: result.format = TextureFormat::BC7; blockBytes = 16; break;
            default: throw std::runtime_error("Unsupported DDS DXGI format");
        }
    } else if (fourcc == 0 && U32(bytes, 88) == 32 && U32(bytes, 96) == 0xFF00 && U32(bytes, 104) == 0xFF000000) {
        if (U32(bytes, 92) == 0xFF && U32(bytes, 100) == 0xFF0000) result.format = TextureFormat::Rgba8;
        else if (U32(bytes, 92) == 0xFF0000 && U32(bytes, 100) == 0xFF) result.format = TextureFormat::Bgra8;
        else throw std::runtime_error("Unsupported DDS pixel masks");
    } else throw std::runtime_error("Unsupported DDS format");
    const uint32_t levels = (std::max)(1u, U32(bytes, 28));
    uint32_t maxLevels = 1;
    for (uint32_t size = (std::max)(result.width, result.height); size > 1; size >>= 1) ++maxLevels;
    if (levels > maxLevels) throw std::runtime_error("Invalid DDS mip count");
    uint32_t width = result.width, height = result.height;
    for (uint32_t i = 0; i < levels; ++i) {
        const size_t rows = blockBytes ? (std::max)(1u, (height + 3) / 4) : height;
        const size_t rowBytes = blockBytes ? (std::max)(1u, (width + 3) / 4) * blockBytes : size_t(width) * 4;
        if (rowBytes * rows > bytes.size() - (std::min)(offset, bytes.size())) throw std::runtime_error("Truncated DDS mip");
        result.mips.push_back({width, height, offset, rowBytes, rows}); offset += rowBytes * rows;
        width = (std::max)(1u, width / 2); height = (std::max)(1u, height / 2);
    }
    result.bytes = std::move(bytes); return result;
}
TextureData LoadImage(const std::vector<uint8_t>& bytes) {
    ZoneScopedN("Resource.DecodeImage");
    int width = 0, height = 0, channels = 0;
    if (!stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width, &height, &channels) || width <= 0 || height <= 0 ||
        uint64_t(width) * uint64_t(height) * 4 > MaxAssetBytes) throw std::runtime_error("Invalid image or decoded image exceeds 64 MiB");
    // Do not write stb's global flip flag from workers.
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
        stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width, &height, &channels, 4), stbi_image_free);
    if (!pixels) throw std::runtime_error(stbi_failure_reason() ? stbi_failure_reason() : "Image decoding failed");
    TextureData result; result.width = width; result.height = height;
    result.bytes.assign(pixels.get(), pixels.get() + size_t(width) * height * 4);
    result.mips.push_back({result.width, result.height, 0, size_t(width) * 4, size_t(height)});
    return result;
}
}

AssetData LoadAssetData(const std::string& path, ResourceKind kind, const CancelCheck& cancelled) {
    ZoneScopedN("Resource.CpuLoad");
    auto bytes = ReadFile(path, cancelled);
    auto extension = std::filesystem::u8path(path).extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    CheckCancelled(cancelled);
    if (kind == ResourceKind::Mesh) {
        if (extension == ".txt") return LoadTextMesh(bytes, cancelled);
        if (extension == ".obj") return LoadObj(bytes, cancelled);
        throw std::runtime_error("Supported mesh formats: .txt, .obj");
    }
    TextureData result = extension == ".dds" ? LoadDds(std::move(bytes)) : LoadImage(bytes);
    CheckCancelled(cancelled); return result;
}
size_t AssetDataBytes(const AssetData& data) {
    if (const auto* mesh = std::get_if<MeshData>(&data)) return mesh->vertices.size() * sizeof(AssetVertex) + mesh->indices.size() * sizeof(uint32_t);
    return std::get<TextureData>(data).bytes.size();
}
const char* ResourceStateName(ResourceState state) {
    switch (state) {
        case ResourceState::Queued: return "Queued";
        case ResourceState::Loading: return "Loading";
        case ResourceState::CpuReady: return "CPU ready";
        case ResourceState::Uploading: return "GPU upload";
        case ResourceState::Ready: return "Ready";
        case ResourceState::Failed: return "Failed";
        case ResourceState::Cancelled: return "Cancelled";
    }
    return "Unknown";
}
