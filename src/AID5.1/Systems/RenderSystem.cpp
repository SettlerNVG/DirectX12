#include "RenderSystem.h"
#include "../Rendering/PrimitiveGeometry.h"
#include "../ECS/World.h"
#include "../Components/Transform.h"
#include "../Components/Hierarchy.h"
#include "../Utils/Logger.h"
#include "../Profiling/Profiler.h"
#include <chrono>
#include <algorithm>
#include <tuple>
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

void RenderSystem::PollMaterials() {
    using Clock = std::chrono::steady_clock;
    if (Clock::now() < m_nextPoll) return;
    m_nextPoll = Clock::now() + std::chrono::milliseconds(300);
    if (m_materials.ReloadChanged()) {
        m_errors.clear();
        if (m_resources) m_resources->ForgetFailedTextures();
        ++m_materialRevision;
    }
}

Material RenderSystem::EditableMaterial(const MeshRenderer& mesh) {
    Material material = m_materials.Resolve(mesh.materialAssetPath).material;
    if (mesh.instance) material.ApplyOverrides(*mesh.instance);
    material.FillDefaults(m_renderer->Parameters(material.pipeline));
    return material;
}

void RenderSystem::RefreshMaterials() {
    m_renderer->ClearMaterialPipelines();
    m_drawSources.clear();
    InvalidateView();
    m_materials.Clear();
    m_errors.clear();
    if (m_resources) m_resources->ForgetFailedTextures();
    ++m_materialRevision;
}

const std::string& RenderSystem::MaterialError(const std::string& path) const {
    static const std::string empty;
    const auto found = m_errors.find(path);
    return found == m_errors.end() ? empty : found->second;
}

void RenderSystem::ReportMaterialError(const std::string& path, const std::string& reason) {
    auto [it, inserted] = m_errors.try_emplace(path, reason);
    if (inserted) LOG_ERROR("Material " + path + ": " + it->second);
}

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
            const auto& entry = m_materials.Resolve(mesh->materialAssetPath);
            auto& source = m_drawSources[i];
            if (mesh->instance && !mesh->materialAssetPath.empty()) {
                source.instance = entry.material;
                source.instance->ApplyOverrides(*mesh->instance);
            }
            const auto& material = source.instance ? *source.instance : entry.material;
            const auto& texturePath = mesh->materialAssetPath.empty() ? mesh->textureAssetPath : material.albedo;
            if (m_resources) {
                if (mesh->meshAssetPath != mesh->requestedMeshPath) {
                    mesh->meshResource = m_resources->Request(mesh->meshAssetPath, ResourceKind::Mesh);
                    mesh->requestedMeshPath = mesh->meshAssetPath;
                }
                if (texturePath != mesh->requestedTexturePath ||
                    (mesh->textureResource && mesh->textureResource->state == ResourceState::Failed &&
                     mesh->textureRevision != m_materialRevision)) {
                    mesh->textureResource = m_resources->Request(texturePath, ResourceKind::Texture);
                    mesh->requestedTexturePath = texturePath;
                    mesh->textureRevision = m_materialRevision;
                }
            }
            object.visible = mesh->visible;
            object.color = {mesh->color.x, mesh->color.y, mesh->color.z, mesh->color.w};
            const bool drawsMesh = mesh->meshResource && mesh->meshResource->state == ResourceState::Ready;
            source.primitive = mesh->primitiveType;
            source.mesh = mesh->meshResource;
            source.texture = mesh->textureResource;
            source.drawsMesh = drawsMesh;
            source.entry = &entry;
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
    m_visible.resize(m_snapshot.size());
    const auto classify = [&](size_t first, size_t last) {
        ZoneScopedN("Render.Classify");
        constexpr MeshBounds primitiveBounds{{-0.5f,-0.5f,-0.5f}, {0.5f,0.5f,0.5f}};
        for (size_t i = first; i < last; ++i) {
            const auto& source = m_drawSources[i];
            const bool imported = source.drawsMesh && source.mesh->bounds.has_value();
            const auto& bounds = imported ? *source.mesh->bounds : primitiveBounds;
            m_visible[i] = m_snapshot[i].visible && (!culling || !source.Values().pipeline.shader.empty() ||
                !OutsideFrustum(m_prepared[i].worldViewProjection, bounds.minimum, bounds.maximum));
        }
    };
    if (m_parallel && m_jobs && m_snapshot.size() > 512) {
        JobGroup group;
        try { m_jobs->Dispatch(group, m_snapshot.size(), 512, classify); }
        catch (...) { m_jobs->Wait(group); throw; }
        m_jobs->Wait(group);
    } else classify(0, m_snapshot.size());

    const auto batchKey = [&](size_t index) {
        const auto& item = m_drawSources[index];
        return std::tie(item.entry->path, item.primitive, item.mesh, item.texture);
    };
    const auto canGroup = [&](size_t index) {
        const auto& item = m_drawSources[index];
        const auto& key = item.Values().pipeline;
        return instancing && !item.instance && !item.Fallback() && key.shader.empty() &&
            !key.blend && key.depthTest && key.depthWrite;
    };
    {
        ZoneScopedN("Render.BuildDrawList");
        m_order.clear();
        culled = 0;
        for (size_t i = 0; i < m_snapshot.size(); ++i) {
            if (m_visible[i]) m_order.push_back(i);
            else if (m_snapshot[i].visible) ++culled;
        }
        // Keep order-dependent materials separate, preserving their scene order.
        for (size_t first = 0; first < m_order.size();) {
            if (!canGroup(m_order[first])) { ++first; continue; }
            size_t end = first + 1;
            while (end < m_order.size() && canGroup(m_order[end])) ++end;
            std::stable_sort(m_order.begin() + first, m_order.begin() + end,
                [&](size_t a, size_t b) { return batchKey(a) < batchKey(b); });
            first = end;
        }
    }
    m_prepareMs = elapsed(prepareStarted);
    const auto submitStarted = Clock::now();
    m_lastRenderedCount = 0;
    drawCalls = 0;
    {
        ZoneScopedN("Render.SubmitDraws");
        const bool recordInJobs = m_parallel && parallelRecording && m_jobs && m_order.size() >= 512;
        if (recordInJobs) m_renderer->BeginParallelDraws();
        for (size_t pos = 0; pos < m_order.size();) {
            const size_t i = m_order[pos++];
            const auto& source = m_drawSources[i];
            const auto& entry = *source.entry;
            const auto& path = entry.path;
            if (!entry.error.empty()) ReportMaterialError(path, entry.error);

            static const Material defaultMaterial;
            auto& object = m_prepared[i];
            if (source.Fallback()) object.color = {1, 0.2f, 0.8f, 1};
            const auto& error = m_renderer->BindMaterial(object, source.Fallback() ? defaultMaterial : source.Values(),
                !source.Fallback() && source.texture && source.texture->state == ResourceState::Ready ? source.texture->gpu : nullptr);
            if (!error.empty()) ReportMaterialError(path, error);
            m_batch.clear();
            m_batch.push_back(object);
            if (canGroup(i)) {
                while (pos < m_order.size() && canGroup(m_order[pos]) && batchKey(i) == batchKey(m_order[pos]))
                    m_batch.push_back(m_prepared[m_order[pos++]]);
            }
            m_renderer->DrawInstances(source.primitive, source.drawsMesh ? source.mesh->gpu : nullptr, m_batch);
            m_lastRenderedCount += static_cast<int>(m_batch.size());
            ++drawCalls;
        }
        if (recordInJobs) m_renderer->EndParallelDraws(*m_jobs);
    }
    TracyPlot("Render.DrawCalls", static_cast<int64_t>(drawCalls));
    TracyPlot("Render.Culled", static_cast<int64_t>(culled));
    m_renderer->ResetMaterialBinding();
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
        if (!m_visible[i]) continue;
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
