#include "RenderSystem.h"
#include "../Rendering/PrimitiveGeometry.h"
#include "../ECS/World.h"
#include "../Components/Transform.h"
#include "../Components/Hierarchy.h"
#include "../Utils/Logger.h"
#include "../Profiling/Profiler.h"
#include <chrono>
#include <cmath>
#include <cstring>
#include <DirectXCollision.h>
#include <unordered_map>

namespace {
using namespace DirectX;

XMMATRIX LoadMatrix(const Matrix4& matrix) {
    XMFLOAT4X4 values;
    std::memcpy(&values, matrix.data(), sizeof(values));
    return XMLoadFloat4x4(&values);
}

template<typename Index>
bool IntersectMesh(const std::array<float, 3>* positions, const Index* indices, size_t count,
    const XMMATRIX& model, FXMVECTOR origin, FXMVECTOR direction, float& nearest) {
    bool hit = false;
    const auto vertex = [&](size_t i) {
        const auto& p = positions[indices ? indices[i] : i];
        return XMVector3TransformCoord(XMVectorSet(p[0], p[1], p[2], 1.0f), model);
    };
    for (size_t i = 0; i + 2 < count; i += 3) {
        const auto a = vertex(i);
        const auto b = vertex(i + 1);
        const auto c = vertex(i + 2);
        // Match the opaque pipeline's back-face culling, including mirrored instances.
        const auto normal = XMVector3Cross(b - a, c - a);
        if (XMVectorGetX(XMVector3Dot(normal, direction)) >= 0.0f) continue;
        float distance = 0.0f;
        if (TriangleTests::Intersects(origin, direction, a, b, c, distance) && distance < nearest) {
            nearest = distance;
            hit = true;
        }
    }
    return hit;
}
}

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
            const bool drawsMesh = mesh->meshResource && mesh->meshResource->state == ResourceState::Ready;
            m_drawSources[i] = {mesh->primitiveType, mesh->meshResource, mesh->textureResource, drawsMesh};
        }
    }
    m_snapshotMs = elapsed(snapshotStarted);
    const auto prepareStarted = Clock::now();
    const auto viewProjection = m_renderer->GetViewProjection();
    try { PrepareRenderObjects(m_snapshot, viewProjection, m_prepared, m_jobs, m_parallel); }
    catch (const std::exception& e) {
        LOG_ERROR(std::string("Render hierarchy rejected: ") + e.what());
        for (auto& object : m_snapshot) object.parent = -1;
        PrepareRenderObjects(m_snapshot, viewProjection, m_prepared, m_jobs, false);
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
            if (source.drawsMesh) m_renderer->DrawMesh(source.mesh->gpu);
            else switch (source.primitive) {
                case PrimitiveType::Triangle: m_renderer->DrawTriangle(); break;
                case PrimitiveType::Quad: m_renderer->DrawQuad(); break;
                case PrimitiveType::Cube: m_renderer->DrawCube(); break;
            }
            ++m_lastRenderedCount;
        }
    }
    m_submitMs = elapsed(submitStarted);
    m_renderedWorld = world;
    m_renderedGeneration = world->GetSceneGeneration();
    m_renderedViewProjection = viewProjection;
}

std::optional<Entity> RenderSystem::Pick(const World& world, float u, float v) const {
    ZoneScopedN("Editor.Pick");
    if (m_renderedWorld != &world || m_renderedGeneration != world.GetSceneGeneration() ||
        !(u >= 0.0f && u < 1.0f && v >= 0.0f && v < 1.0f)) return std::nullopt;

    using namespace DirectX;
    XMVECTOR determinant;
    const auto inverse = XMMatrixInverse(&determinant, LoadMatrix(m_renderedViewProjection));
    const float det = XMVectorGetX(determinant);
    if (!std::isfinite(det) || det == 0.0f) return std::nullopt;
    const float x = u * 2.0f - 1.0f, y = 1.0f - v * 2.0f;
    const auto origin = XMVector3TransformCoord(XMVectorSet(x, y, 0.0f, 1.0f), inverse);
    const auto farPoint = XMVector3TransformCoord(XMVectorSet(x, y, 1.0f, 1.0f), inverse);
    const auto ray = farPoint - origin;
    float nearest = XMVectorGetX(XMVector3Length(ray));
    if (!std::isfinite(nearest) || nearest <= 0.0f) return std::nullopt;
    const auto direction = ray / nearest;

    Entity selected = NULL_ENTITY;
    for (size_t i = 0; i < m_snapshot.size(); ++i) {
        const auto& object = m_snapshot[i];
        if (!object.visible) continue;
        const auto* current = world.GetComponent<MeshRenderer>(object.entity);
        if (!current || !current->visible) continue;
        const auto& source = m_drawSources[i];
        const auto* geometry = source.drawsMesh ? source.mesh->pickGeometry.get() : nullptr;
        if (source.drawsMesh && !geometry) continue;
        const MeshBounds bounds = geometry && source.mesh->bounds ? *source.mesh->bounds :
            MeshBounds{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}};
        const auto model = LoadMatrix(m_prepared[i].world);
        const XMFLOAT3 minimum(bounds.minimum.data());
        const XMFLOAT3 maximum(bounds.maximum.data());
        BoundingBox local, box;
        BoundingBox::CreateFromPoints(local, XMLoadFloat3(&minimum), XMLoadFloat3(&maximum));
        local.Transform(box, model);
        float entry = 0.0f;
        if (!box.Intersects(origin, direction, entry) || entry >= nearest) continue;

        using namespace PrimitiveGeometry;
        constexpr const uint16_t* unindexed = nullptr;
        bool hit = false;
        if (geometry) {
            hit = IntersectMesh(geometry->positions.data(), geometry->indices.data(),
                geometry->indices.size(), model, origin, direction, nearest);
        } else {
            switch (source.primitive) {
                case PrimitiveType::Triangle:
                    hit = IntersectMesh(Triangle, unindexed, std::size(Triangle), model, origin, direction, nearest);
                    break;
                case PrimitiveType::Quad:
                    hit = IntersectMesh(Quad, unindexed, std::size(Quad), model, origin, direction, nearest);
                    break;
                case PrimitiveType::Cube:
                    hit = IntersectMesh(Cube, CubeIndices, std::size(CubeIndices), model, origin, direction, nearest);
                    break;
            }
        }
        if (hit) selected = object.entity;
    }
    return selected;
}
