#pragma once

#include "../ECS/Entity.h"
#include "../ECS/System.h"
#include "../Rendering/RenderAdapter.h"
#include <DirectXMath.h>
#include <optional>
#include <chrono>
#include <unordered_map>
#include "../Jobs/JobSystem.h"
#include "../Resources/ResourceManager.h"
#include "../Rendering/RenderPreparation.h"
#include "../Components/MeshRenderer.h"

class World;

struct ViewportHit {
    Entity entity = NULL_ENTITY;
    DirectX::XMFLOAT3 position{};
};

// Система рендеринга для отрисовки всех сущностей с Transform и MeshRenderer
class RenderSystem : public System {
public:
    RenderSystem(RenderAdapter* renderer, JobSystem* jobs = nullptr, ResourceManager* resources = nullptr);
    ~RenderSystem() override = default;
    
    void Update(World* world, float deltaTime) override;
    // UV coordinates refer to the displayed viewport. An empty optional means it has no current frame.
    std::optional<ViewportHit> TraceViewport(const World& world, float u, float v) const;
    std::optional<Entity> Pick(const World& world, float u, float v) const;
    void InvalidateView() { m_renderedWorld = nullptr; }
    int GetLastRenderedCount() const { return m_lastRenderedCount; }
    void SetParallel(bool parallel) { m_parallel = parallel; }
    bool IsParallel() const { return m_parallel; }
    double GetPrepareMs() const { return m_prepareMs; }
    double GetSnapshotMs() const { return m_snapshotMs; }
    double GetSubmitMs() const { return m_submitMs; }
    void RefreshMaterials();
    void PollMaterials();
    Material EditableMaterial(const MeshRenderer& mesh);
    Material EditableMaterial(const std::string& path, const std::optional<MaterialOverrides>& instance);
    void DrawMaterialPreview(MeshRenderer& mesh, ResourceUploader& uploader, float yaw, float pitch,
        const DirectX::XMFLOAT3& eye);
    bool culling = true, instancing = true, parallelRecording = true;
    size_t culled = 0, drawCalls = 0;
    const std::string& MaterialError(const std::string& path, const Material* values = nullptr) const;

private:
    RenderAdapter* m_renderer;
    int m_lastRenderedCount;
    
    JobSystem* m_jobs;
    ResourceManager* m_resources;
    bool m_parallel = true;
    double m_prepareMs = 0, m_snapshotMs = 0, m_submitMs = 0;
    std::vector<RenderSnapshot> m_snapshot;
    std::vector<PreparedObject> m_prepared;
    struct DrawSource {
        PrimitiveType primitive{};
        ResourceHandle mesh, texture;
        bool drawsMesh = false;
        const MaterialEntry* entry = nullptr;
        std::optional<Material> instance;
        std::vector<MaterialLayer> layers;
        const Material& Values() const { return instance ? *instance : entry->material; }
        bool Fallback() const {
            return !entry->error.empty() || (mesh && !drawsMesh) ||
                (texture && texture->state == ResourceState::Failed);
        }
    };
    void ResolveMaterial(MeshRenderer& mesh, DrawSource& source);
    ResourceHandle RequestTexture(const std::string& path);
    bool ResolveMaps(const Material& material, MaterialTextures& textures);
    size_t DrawSurface(const DrawSource& source, const std::shared_ptr<GpuAsset>& geometry,
        std::vector<PreparedObject>& objects);
    std::shared_ptr<GpuAsset> m_previewSphere, m_previewFloor;
    std::chrono::steady_clock::time_point m_nextPoll{};
    uint64_t m_materialRevision = 0;
    MaterialLibrary m_materials;
    std::unordered_map<std::string, ResourceHandle> m_textures;
    std::unordered_map<std::string, std::string> m_errors;
    void ReportMaterialError(const std::string& path, const std::string& reason);
    std::vector<DrawSource> m_drawSources;
    std::vector<size_t> m_order;
    std::vector<PreparedObject> m_batch;
    std::vector<uint8_t> m_visible;
    const World* m_renderedWorld = nullptr;
    uint64_t m_renderedGeneration = 0;
    Matrix4 m_renderedViewProjection{};
};
