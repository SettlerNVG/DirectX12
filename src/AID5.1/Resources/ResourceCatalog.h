#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "../Jobs/JobSystem.h"
#include "AssetData.h"

enum class AssetType {
    Mesh,
    Texture,
    Shader,
    Material,
    Audio,
    Other
};

struct AssetInfo {
    AssetType type;
    std::string name;
    std::string path;
    uintmax_t sizeBytes;
};

class ResourceCatalog {
public:
    static ResourceCatalog& GetInstance();

    void SetProjectRoot(const std::string& root);
    void Initialize(JobSystem& jobs, const std::string& root, const std::string& showcase = {});
    void Refresh();
    void Pump();
    void Shutdown();
    bool IsRefreshing() const { return !m_scanGroup.IsComplete(); }

    const std::vector<AssetInfo>& GetAssets() const { return m_assets; }
    std::vector<const AssetInfo*> GetAssetsByType(AssetType type) const;

    size_t GetAssetCount() const { return m_assets.size(); }
    uintmax_t GetTotalSizeBytes() const { return m_totalSizeBytes; }

private:
    ResourceCatalog() = default;
    void RefreshSynchronous(const CancelCheck& cancelled = {});

    void ScanDirectory(const std::string& directory, const CancelCheck& cancelled);
    AssetType ClassifyExtension(const std::string& extension) const;

    std::string m_projectRoot;
    std::string m_showcaseRoot;
    std::vector<AssetInfo> m_assets;
    uintmax_t m_totalSizeBytes = 0;
    struct ScanResult {
        std::mutex mutex;
        std::vector<AssetInfo> assets;
        uintmax_t bytes = 0;
        bool ready = false;
        std::atomic<bool> cancelled{false};
        std::string error;
    };
    std::shared_ptr<ScanResult> m_result = std::make_shared<ScanResult>();
    JobSystem* m_jobs = nullptr;
    JobGroup m_scanGroup;
};
