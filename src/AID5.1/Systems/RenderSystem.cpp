#include "RenderSystem.h"
#include "../ECS/World.h"
#include "../Components/Transform.h"
#include "../Components/Hierarchy.h"
#include "../Utils/Logger.h"
#include "../Profiling/Profiler.h"
#include <chrono>
#include <unordered_map>

RenderSystem::RenderSystem(RenderAdapter* renderer, JobSystem* jobs, ResourceManager* resources)
    : m_renderer(renderer), m_lastRenderedCount(0), m_jobs(jobs), m_resources(resources) {}

void RenderSystem::Update(World* world, float deltaTime) {
    (void)deltaTime;
    ZoneScopedN("RenderSystem");
    using Clock = std::chrono::steady_clock;
    const auto snapshotStarted = Clock::now();
    auto elapsed = [](Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); };
    {
        ZoneScopedN("Render.Snapshot");
        // Include identity-transform parents so an intermediate group without a
        // Transform does not break inheritance from its ancestors.
        const auto& entities = world->GetAllEntities();
        m_snapshot.clear(); m_snapshot.resize(entities.size());
        m_drawSources.clear(); m_drawSources.resize(entities.size());
        std::unordered_map<Entity, size_t> indices; indices.reserve(entities.size());
        for (size_t i = 0; i < entities.size(); ++i) indices.emplace(entities[i], i);
        for (size_t i = 0; i < entities.size(); ++i) {
            const auto entity = entities[i]; const auto* transform = world->GetComponent<Transform>(entity);
            auto& object = m_snapshot[i]; object.entity = entity;
            if (transform) {
                object.position = {transform->position.x, transform->position.y, transform->position.z};
                object.rotation = {transform->rotation.x, transform->rotation.y, transform->rotation.z};
                object.scale = {transform->scale.x, transform->scale.y, transform->scale.z};
            }
            if (const auto* hierarchy = world->GetComponent<Hierarchy>(entity)) {
                const auto found = indices.find(hierarchy->parent);
                if (hierarchy->HasParent() && found != indices.end()) object.parent = static_cast<int32_t>(found->second);
            }
            if (!transform) continue;
            auto* mesh = world->GetComponent<MeshRenderer>(entity);
            if (!mesh) continue;
            if (m_resources) {
                if (mesh->meshAssetPath != mesh->requestedMeshPath) {
                    mesh->meshResource = m_resources->Request(mesh->meshAssetPath, ResourceKind::Mesh);
                    mesh->requestedMeshPath = mesh->meshAssetPath;
                }
                if (mesh->textureAssetPath != mesh->requestedTexturePath) {
                    mesh->textureResource = m_resources->Request(mesh->textureAssetPath, ResourceKind::Texture);
                    mesh->requestedTexturePath = mesh->textureAssetPath;
                }
            }
            object.visible = mesh->visible;
            object.color = {mesh->color.x, mesh->color.y, mesh->color.z, mesh->color.w};
            if (mesh->meshResource && mesh->meshResource->state != ResourceState::Ready) object.color = {1.0f, 0.2f, 0.8f, 1.0f};
            m_drawSources[i] = {mesh->primitiveType, mesh->meshResource, mesh->textureResource};
        }
    }
    m_snapshotMs = elapsed(snapshotStarted);
    const auto prepareStarted = Clock::now();
    try { PrepareRenderObjects(m_snapshot, m_renderer->GetViewProjection(), m_prepared, m_jobs, m_parallel); }
    catch (const std::exception& e) {
        LOG_ERROR(std::string("Render hierarchy rejected: ") + e.what());
        for (auto& object : m_snapshot) object.parent = -1;
        PrepareRenderObjects(m_snapshot, m_renderer->GetViewProjection(), m_prepared, m_jobs, false);
    }
    m_prepareMs = elapsed(prepareStarted);
    const auto submitStarted = Clock::now(); m_lastRenderedCount = 0;
    {
        ZoneScopedN("Render.SubmitDraws");
        for (size_t i = 0; i < m_snapshot.size(); ++i) {
            if (!m_snapshot[i].visible) continue;
            const auto& source = m_drawSources[i];
            m_renderer->SetPreparedObject(m_prepared[i]);
            m_renderer->BindTexture(source.texture && source.texture->state == ResourceState::Ready ? source.texture->gpu : nullptr);
            if (source.mesh && source.mesh->state == ResourceState::Ready) m_renderer->DrawMesh(source.mesh->gpu);
            else switch (source.primitive) {
                case PrimitiveType::Triangle: m_renderer->DrawTriangle(); break;
                case PrimitiveType::Quad: m_renderer->DrawQuad(); break;
                case PrimitiveType::Cube: m_renderer->DrawCube(); break;
            }
            ++m_lastRenderedCount;
        }
    }
    m_submitMs = elapsed(submitStarted);
}
