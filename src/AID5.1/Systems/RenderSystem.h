#pragma once

#include "../ECS/Entity.h"
#include "../ECS/System.h"
#include "../Rendering/RenderAdapter.h"
#include <DirectXMath.h>
#include <optional>
#include "../Jobs/JobSystem.h"
#include "../Resources/ResourceManager.h"
#include "../Rendering/RenderPreparation.h"
#include "../Components/MeshRenderer.h"

class World;

// Система рендеринга для отрисовки всех сущностей с Transform и MeshRenderer
class RenderSystem : public System {
public:
    RenderSystem(RenderAdapter* renderer, JobSystem* jobs = nullptr, ResourceManager* resources = nullptr);
    ~RenderSystem() override = default;
    
    void Update(World* world, float deltaTime) override;
    // UV coordinates refer to the displayed viewport. An empty optional means it has no current frame.
    std::optional<Entity> Pick(const World& world, float u, float v) const;
    void InvalidateView() { m_renderedWorld = nullptr; }
    int GetLastRenderedCount() const { return m_lastRenderedCount; }
    void SetParallel(bool parallel) { m_parallel = parallel; }
    bool IsParallel() const { return m_parallel; }
    double GetPrepareMs() const { return m_prepareMs; }
    double GetSnapshotMs() const { return m_snapshotMs; }
    double GetSubmitMs() const { return m_submitMs; }

private:
    RenderAdapter* m_renderer;
    int m_lastRenderedCount;
    
    JobSystem* m_jobs;
    ResourceManager* m_resources;
    bool m_parallel = true;
    double m_prepareMs = 0, m_snapshotMs = 0, m_submitMs = 0;
    std::vector<RenderSnapshot> m_snapshot;
    std::vector<PreparedObject> m_prepared;
    struct DrawSource { PrimitiveType primitive; ResourceHandle mesh, texture; bool drawsMesh = false; };
    std::vector<DrawSource> m_drawSources;
    const World* m_renderedWorld = nullptr;
    uint64_t m_renderedGeneration = 0;
    Matrix4 m_renderedViewProjection{};
};
