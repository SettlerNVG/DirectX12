#pragma once

#include "AssetData.h"
#include "../Jobs/JobSystem.h"
#include <chrono>
#include <deque>
#include <unordered_map>

struct ResourceStats {
    size_t queued = 0, loading = 0, cpuReady = 0, uploading = 0, ready = 0, failed = 0;
    size_t completionBytes = 0, uploadedThisFrame = 0;
    double pumpMs = 0;
};
class ResourceManager {
public:
    ResourceManager(JobSystem& jobs, ResourceUploader& uploader);
    ~ResourceManager();
    ResourceHandle Request(const std::string& path, ResourceKind kind, JobPriority priority = JobPriority::Normal);
    // Call on main thread between BeginFrame and scene rendering.
    void Pump();
    void Shutdown();
    void ClearCache();
    void ForgetFailedTextures();
    void SetSynchronous(bool enabled) { m_synchronous = enabled; }
    bool IsSynchronous() const { return m_synchronous; }
    bool IsIdle() const;
    ResourceStats GetStats() const;
    size_t maxUploadsPerFrame = 1;
    double pumpBudgetMs = 2.0;

private:
    struct Completion {
        ResourceHandle record;
        std::shared_ptr<AssetData> data;
        std::unique_ptr<PickGeometry> pickGeometry;
        std::string error;
        size_t Bytes() const;
    };
    struct Mailbox { std::mutex mutex; std::deque<Completion> completed; std::atomic<bool> cancelled{false}; };
    struct RequestEntry { ResourceHandle record; JobPriority priority; };
    JobSystem& m_jobs;
    ResourceUploader& m_uploader;
    JobGroup m_loads;
    std::shared_ptr<Mailbox> m_mailbox = std::make_shared<Mailbox>();
    std::unordered_map<std::string, ResourceHandle> m_cache;
    std::array<std::deque<RequestEntry>, 3> m_pending;
    std::deque<Completion> m_ready;
    size_t m_inFlight = 0; // Includes completed CPU payloads until consumed by the pump.
    ResourceStats m_lastPump;
    bool m_stopped = false, m_synchronous = false;
    static constexpr size_t MaxInFlight = 4;
    void StartPending();
};
