#include "ResourceManager.h"
#include "../Profiling/Profiler.h"
#include <filesystem>
#include <stdexcept>

ResourceManager::ResourceManager(JobSystem& jobs, ResourceUploader& uploader) : m_jobs(jobs), m_uploader(uploader) {}
ResourceManager::~ResourceManager() { Shutdown(); }

size_t ResourceManager::Completion::Bytes() const {
    return (data ? AssetDataBytes(*data) : 0) +
        (pickGeometry ? pickGeometry->positions.size() * sizeof(std::array<float, 3>) : 0);
}

ResourceHandle ResourceManager::Request(const std::string& path, ResourceKind kind, JobPriority priority) {
    ZoneScopedN("Resource.Request");
    if (m_stopped || path.empty()) return {};
    std::error_code ec;
    // Normalize without probing files or resolving symlinks on the frame thread.
    auto normalized = std::filesystem::absolute(std::filesystem::u8path(path), ec).lexically_normal();
    if (ec) normalized = std::filesystem::u8path(path).lexically_normal();
    const std::string canonicalPath = normalized.u8string();
    const std::string key = std::to_string(static_cast<int>(kind)) + ":" + canonicalPath;
    const auto found = m_cache.find(key);
    if (found != m_cache.end()) return found->second;
    auto record = std::make_shared<ResourceRecord>();
    record->path = canonicalPath; record->kind = kind;
    m_cache.emplace(key, record);
    m_pending[static_cast<size_t>(priority)].push_back({record, priority});
    return record;
}

void ResourceManager::StartPending() {
    while (m_inFlight < MaxInFlight) {
        RequestEntry entry; bool found = false;
        for (auto& queue : m_pending) if (!queue.empty()) {
            entry = std::move(queue.front()); queue.pop_front(); found = true; break;
        }
        if (!found) return;
        entry.record->state = ResourceState::Loading;
        ++m_inFlight;
        const auto mailbox = m_mailbox;
        auto load = [mailbox, record = entry.record] {
            Completion completion; completion.record = record;
            try {
                completion.data = std::make_shared<AssetData>(LoadAssetData(record->path, record->kind, [mailbox] { return mailbox->cancelled.load(); }));
                if (const auto* mesh = std::get_if<MeshData>(completion.data.get())) {
                    completion.pickGeometry = std::make_unique<PickGeometry>();
                    auto& positions = completion.pickGeometry->positions;
                    positions.reserve(mesh->vertices.size());
                    for (const auto& vertex : mesh->vertices) positions.push_back(vertex.position);
                }
            } catch (const std::exception& e) { completion.error = e.what(); }
              catch (...) { completion.error = "Unknown loader error"; }
            std::lock_guard<std::mutex> lock(mailbox->mutex);
            if (!mailbox->cancelled.load()) mailbox->completed.push_back(std::move(completion));
        };
        if (m_synchronous) { load(); }
        else if (!m_jobs.Submit(m_loads, load, JobLane::Streaming, entry.priority)) {
            --m_inFlight; entry.record->state = ResourceState::Cancelled;
        }
    }
}

void ResourceManager::Pump() {
    ZoneScopedN("Resource.MainThreadPump");
    if (m_stopped) return;
    const auto started = std::chrono::steady_clock::now();
    m_lastPump.uploadedThisFrame = 0;
    // The baseline reads/decodes the identical assets on this thread, unbudgeted.
    // Both modes use exactly the same GPU finalization and fence polling.
    StartPending();
    {
        std::lock_guard<std::mutex> lock(m_mailbox->mutex);
        while (!m_mailbox->completed.empty()) {
            auto completion = std::move(m_mailbox->completed.front()); m_mailbox->completed.pop_front();
            completion.record->state = ResourceState::CpuReady;
            m_ready.push_back(std::move(completion));
        }
    }
    for (auto& [key, record] : m_cache) {
        if (record->state == ResourceState::Uploading && record->gpu && record->gpu->IsReady()) record->state = ResourceState::Ready;
    }
    size_t uploadAttempts = 0;
    while (!m_ready.empty() && uploadAttempts < maxUploadsPerFrame) {
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        // A single upload is indivisible; maxUploadsPerFrame is the hard limit.
        if (uploadAttempts && elapsed >= pumpBudgetMs) break;
        auto completion = std::move(m_ready.front()); m_ready.pop_front(); --m_inFlight;
        if (!completion.error.empty()) {
            completion.record->state = ResourceState::Failed; completion.record->error = std::move(completion.error); continue;
        }
        ++uploadAttempts;
        try {
            ZoneScopedN("Resource.GpuFinalize");
            completion.record->gpu = m_uploader.Upload(*completion.data);
            if (!completion.record->gpu) throw std::runtime_error("GPU upload failed");
            if (auto* mesh = std::get_if<MeshData>(completion.data.get())) {
                completion.record->bounds = mesh->bounds;
                completion.pickGeometry->indices = std::move(mesh->indices);
                completion.record->pickGeometry = std::move(completion.pickGeometry);
            }
            completion.record->state = completion.record->gpu->IsReady() ? ResourceState::Ready : ResourceState::Uploading;
            ++m_lastPump.uploadedThisFrame;
        } catch (const std::exception& e) {
            completion.record->state = ResourceState::Failed; completion.record->error = e.what();
        }
    }
    m_lastPump.pumpMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    [[maybe_unused]] const auto stats = GetStats();
    TracyPlot("Resources.Pending", static_cast<int64_t>(stats.queued + stats.loading + stats.cpuReady));
    TracyPlot("Resources.CpuReadyBytes", static_cast<int64_t>(stats.completionBytes));
}

void ResourceManager::Shutdown() {
    if (m_stopped) return;
    ZoneScopedN("Resource.Shutdown");
    m_stopped = true; m_mailbox->cancelled.store(true);
    // No mutex is held while waiting. Workers only touch their shared mailbox.
    try { m_jobs.Wait(m_loads); } catch (...) { /* A preceding pool shutdown cancelled queued jobs. */ }
    for (auto& [key, record] : m_cache) {
        if (record->state != ResourceState::Ready && record->state != ResourceState::Failed) record->state = ResourceState::Cancelled;
    }
    for (auto& pending : m_pending) pending.clear();
    m_ready.clear();
    { std::lock_guard<std::mutex> lock(m_mailbox->mutex); m_mailbox->completed.clear(); }
    m_inFlight = 0;
}
void ResourceManager::ForgetFailedTextures() {
    for (auto it = m_cache.begin(); it != m_cache.end();) {
        const auto& record = it->second;
        if (record->kind == ResourceKind::Texture && record->state == ResourceState::Failed)
            it = m_cache.erase(it);
        else ++it;
    }
}
void ResourceManager::ClearCache() {
    if (!IsIdle()) throw std::runtime_error("Wait until streaming completes before clearing the cache");
    m_cache.clear();
}
bool ResourceManager::IsIdle() const {
    for (const auto& [key, record] : m_cache) {
        if (record->state != ResourceState::Ready && record->state != ResourceState::Failed && record->state != ResourceState::Cancelled) return false;
    }
    return true;
}
ResourceStats ResourceManager::GetStats() const {
    auto stats = m_lastPump;
    stats.queued = stats.loading = stats.cpuReady = stats.uploading = stats.ready = stats.failed = stats.completionBytes = 0;
    for (const auto& [key, record] : m_cache) {
        switch (record->state) {
            case ResourceState::Queued: ++stats.queued; break;
            case ResourceState::Loading: ++stats.loading; break;
            case ResourceState::CpuReady: ++stats.cpuReady; break;
            case ResourceState::Uploading: ++stats.uploading; break;
            case ResourceState::Ready: ++stats.ready; break;
            case ResourceState::Failed: ++stats.failed; break;
            case ResourceState::Cancelled: break;
        }
    }
    for (const auto& completion : m_ready) stats.completionBytes += completion.Bytes();
    { std::lock_guard<std::mutex> lock(m_mailbox->mutex);
      for (const auto& completion : m_mailbox->completed) stats.completionBytes += completion.Bytes(); }
    return stats;
}
