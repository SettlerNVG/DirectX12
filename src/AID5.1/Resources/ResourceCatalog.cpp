#include "ResourceCatalog.h"
#include "../Rendering/Material.h"
#include "../Utils/Logger.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <unordered_set>
#include "../Profiling/Profiler.h"

namespace fs = std::filesystem;

ResourceCatalog& ResourceCatalog::GetInstance() {
    static ResourceCatalog instance;
    return instance;
}

void ResourceCatalog::SetProjectRoot(const std::string& root) {
    m_projectRoot = root;
}

void ResourceCatalog::Refresh() {
    if (!m_jobs) { RefreshSynchronous(); return; }
    if (!m_scanGroup.IsComplete()) return;
    m_scanGroup = JobGroup{};
    const auto result = m_result;
    result->cancelled.store(false);
    const auto root = m_projectRoot;
    m_jobs->Submit(m_scanGroup, [result, root, showcase = m_showcaseRoot] {
        ZoneScopedN("Catalog.Scan");
        ResourceCatalog catalog; catalog.SetProjectRoot(root); catalog.m_showcaseRoot = showcase;
        try { catalog.RefreshSynchronous([result] { return result->cancelled.load(); }); }
        catch (const std::exception& e) { std::lock_guard<std::mutex> lock(result->mutex); result->error = e.what(); return; }
        std::lock_guard<std::mutex> lock(result->mutex);
        if (result->cancelled.load()) return;
        result->assets = std::move(catalog.m_assets); result->bytes = catalog.m_totalSizeBytes; result->ready = true;
    }, JobLane::Streaming, JobPriority::Low);
}
void ResourceCatalog::Initialize(JobSystem& jobs, const std::string& root, const std::string& showcase) {
    Shutdown(); m_result = std::make_shared<ScanResult>(); m_scanGroup = JobGroup{};
    m_jobs = &jobs; m_projectRoot = root; m_showcaseRoot = showcase;
}
void ResourceCatalog::Pump() {
    std::lock_guard<std::mutex> lock(m_result->mutex);
    if (m_result->ready) {
        m_assets = std::move(m_result->assets); m_totalSizeBytes = m_result->bytes; m_result->ready = false;
    }
    if (!m_result->error.empty()) { LOG_ERROR(m_result->error); m_result->error.clear(); }
}
void ResourceCatalog::Shutdown() {
    m_result->cancelled.store(true);
    if (m_jobs) { try { m_jobs->Wait(m_scanGroup); } catch (...) {} m_jobs = nullptr; }
}
void ResourceCatalog::RefreshSynchronous(const CancelCheck& cancelled) {
    m_assets.clear();
    m_totalSizeBytes = 0;

    if (m_projectRoot.empty()) {
        m_projectRoot = ".";
    }

    const auto projectRoot = fs::absolute(fs::u8path(m_projectRoot)).lexically_normal();
    const auto renderAssets = LocateRenderAssets(projectRoot);
    std::vector<fs::path> roots = {
        projectRoot / "Assets", renderAssets, projectRoot / "Textures",
        projectRoot / "Shaders", projectRoot / "Models"
    };
    if (!m_showcaseRoot.empty()) roots.emplace_back(fs::u8path(m_showcaseRoot));

    // The sample meshes live next to AID5.1, including when launched from bin/Release.
    // Chapter 17 contains the same car and skull as Chapter 11.
    for (auto parent = renderAssets.parent_path(); !parent.empty(); parent = parent.parent_path()) {
        const auto source = parent / "src";
        std::error_code ec;
        if (fs::is_directory(source / "AID5.1", ec)) {
            roots.push_back(source / "Textures");
            auto models = source / "Chapter 11 Stenciling/StencilDemo/Models";
            if (!fs::is_directory(models, ec)) models = source / "Chapter 17 Picking/Picking/Models";
            roots.push_back(models);
            roots.push_back(source / "Chapter 23 Character Animation/SkinnedMesh/Models");
            break;
        }
        if (parent == parent.parent_path()) break;
    }

    std::unordered_set<fs::path> scanned;
    for (const auto& root : roots) {
        if (cancelled && cancelled()) return;
        const auto directory = fs::absolute(root).lexically_normal();
        if (scanned.insert(directory).second) ScanDirectory(directory.u8string(), cancelled);
    }

    std::sort(m_assets.begin(), m_assets.end(), [](const AssetInfo& a, const AssetInfo& b) {
        if (a.type != b.type) {
            return static_cast<int>(a.type) < static_cast<int>(b.type);
        }
        return a.name < b.name;
    });

    LOG_INFO("ResourceCatalog refreshed: " + std::to_string(m_assets.size()) + " assets indexed");
}

std::vector<const AssetInfo*> ResourceCatalog::GetAssetsByType(AssetType type) const {
    std::vector<const AssetInfo*> result;
    for (const auto& asset : m_assets) {
        if (asset.type == type) {
            result.push_back(&asset);
        }
    }
    return result;
}

void ResourceCatalog::ScanDirectory(const std::string& directory, const CancelCheck& cancelled) {
    std::error_code ec;
    const auto directoryPath = fs::u8path(directory);
    if (!fs::exists(directoryPath, ec) || !fs::is_directory(directoryPath, ec)) {
        return;
    }

    static const std::unordered_set<std::string> ignoredExtensions = {
        ".pdb", ".ilk", ".idb", ".tlog", ".log", ".exe", ".lib", ".dll"
    };

    for (const auto& entry : fs::recursive_directory_iterator(directoryPath, fs::directory_options::skip_permission_denied, ec)) {
        if (cancelled && cancelled()) return;
        if (ec || !entry.is_regular_file(ec)) {
            continue;
        }

        const fs::path path = entry.path();
        std::string extension = path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });

        if (ignoredExtensions.find(extension) != ignoredExtensions.end()) {
            continue;
        }

        AssetType type = ClassifyExtension(extension);
        if (type == AssetType::Other) {
            continue;
        }
        if (extension == ".txt") {
            std::ifstream input(path);
            std::string vertices, triangles;
            size_t vertexCount, triangleCount;
            if (!(input >> vertices >> vertexCount >> triangles >> triangleCount) ||
                vertices != "VertexCount:" || triangles != "TriangleCount:" || !vertexCount || !triangleCount) {
                continue;
            }
        }

        uintmax_t size = entry.file_size(ec);
        if (ec) {
            size = 0;
            ec.clear();
        }

        AssetInfo info;
        info.type = type;
        info.name = path.filename().u8string();
        if (extension == ".txt") {
            info.name = path.stem().u8string();
            if (!info.name.empty()) {
                info.name.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(info.name.front())));
            }
        }
        info.path = path.lexically_normal().u8string();
        info.sizeBytes = size;

        m_totalSizeBytes += size;
        m_assets.push_back(std::move(info));
    }
}

AssetType ResourceCatalog::ClassifyExtension(const std::string& extension) const {
    if (extension == ".txt" || extension == ".obj") {
        return AssetType::Mesh;
    }
    if (extension == ".dds" || extension == ".png" || extension == ".jpg" || extension == ".jpeg" || extension == ".bmp" || extension == ".tga") {
        return AssetType::Texture;
    }
    if (extension == ".hlsl" || extension == ".fx" || extension == ".hlsli") {
        return AssetType::Shader;
    }
    if (extension == ".mat") {
        return AssetType::Material;
    }
    if (extension == ".wav") {
        return AssetType::Audio;
    }
    return AssetType::Other;
}
