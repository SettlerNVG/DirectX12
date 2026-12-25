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

Matrix4 StoreMatrix(const XMMATRIX& matrix) {
    XMFLOAT4X4 values;
    XMStoreFloat4x4(&values, matrix);
    Matrix4 result;
    std::memcpy(result.data(), &values, sizeof(result));
    return result;
}

void ConnectRings(MeshData& mesh, uint32_t segments) {
    const auto start = static_cast<uint32_t>(mesh.vertices.size()) - 2 * (segments + 1);
    for (uint32_t i = 0; i < segments; ++i) {
        const auto a = start + i;
        const auto b = a + segments + 1;
        mesh.indices.insert(mesh.indices.end(), {a, a + 1, b, a + 1, b + 1, b});
    }
}

MeshData PreviewSphere() {
    constexpr uint32_t segments = 192, rings = 128;
    MeshData mesh;
    mesh.vertices.reserve((rings + 1) * (segments + 1));
    mesh.indices.reserve(rings * segments * 6);
    for (uint32_t row = 0; row <= rings; ++row) {
        const float v = float(row) / rings;
        const float radius = std::sin(v * XM_PI);
        const float y = std::cos(v * XM_PI);
        for (uint32_t column = 0; column <= segments; ++column) {
            const float u = float(column) / segments;
            const float angle = (u - 0.5f) * XM_2PI;
            AssetVertex vertex;
            vertex.position = {radius * std::sin(angle), y, -radius * std::cos(angle)};
            vertex.normal = vertex.position;
            vertex.uv = {u, v};
            mesh.vertices.push_back(vertex);
        }
        if (row) ConnectRings(mesh, segments);
    }
    return mesh;
}

MeshData PreviewFloor() {
    constexpr uint32_t segments = 64;
    // Radial vertex colors give the sphere a soft contact shadow on the studio floor.
    constexpr std::pair<float, float> rings[] = {
        {0.0f, 0.025f}, {0.6f, 0.04f}, {1.0f, 0.10f}, {1.6f, 0.18f}, {3.0f, 0.20f}, {8.0f, 0.105f}, {24.0f, 0.105f}
    };
    MeshData mesh;
    for (const auto& [radius, intensity] : rings) {
        for (uint32_t i = 0; i <= segments; ++i) {
            const float angle = XM_2PI * i / segments;
            AssetVertex vertex;
            vertex.position = {radius * std::cos(angle), -1.0f, radius * std::sin(angle)};
            vertex.color = {intensity, intensity * 1.15f, intensity * 1.4f, 1};
            mesh.vertices.push_back(vertex);
        }
        if (radius > 0) ConnectRings(mesh, segments);
    }
    return mesh;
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
        m_textures.clear();
        if (m_resources) m_resources->ForgetFailedTextures();
        ++m_materialRevision;
    }
}

Material RenderSystem::EditableMaterial(const MeshRenderer& mesh) {
    auto material = EditableMaterial(mesh.materialAssetPath, mesh.instance);
    if (mesh.materialAssetPath.empty() && (!mesh.instance || !mesh.instance->albedo))
        material.albedo = mesh.textureAssetPath;
    return material;
}

Material RenderSystem::EditableMaterial(const std::string& path, const std::optional<MaterialOverrides>& instance) {
    Material material = m_materials.Resolve(path).material;
    if (instance) material.ApplyOverrides(*instance);
    material.FillDefaults(m_renderer->Parameters(material.pipeline));
    return material;
}

void RenderSystem::RefreshMaterials() {
    m_renderer->ClearMaterialPipelines();
    m_drawSources.clear();
    InvalidateView();
    m_materials.Clear();
    m_errors.clear();
    m_textures.clear();
    if (m_resources) m_resources->ForgetFailedTextures();
    ++m_materialRevision;
}

const std::string& RenderSystem::MaterialError(const std::string& path, const Material* values) const {
    static const std::string empty;
    const auto found = m_errors.find(path);
    if (found != m_errors.end()) return found->second;
    if (values) {
        const auto texture = m_errors.find(values->albedo);
        if (texture != m_errors.end()) return texture->second;
        for (const auto& map : values->maps) {
            if (map.empty()) continue;
            const auto error = m_errors.find(map);
            if (error != m_errors.end()) return error->second;
        }
    }
    return empty;
}

void RenderSystem::ReportMaterialError(const std::string& path, const std::string& reason) {
    auto [it, inserted] = m_errors.try_emplace(path, reason);
    if (inserted) LOG_ERROR("Material " + path + ": " + it->second);
}

void RenderSystem::ResolveMaterial(MeshRenderer& mesh, DrawSource& source) {
    source.entry = &m_materials.Resolve(mesh.materialAssetPath);
    if (mesh.instance || !mesh.layers.empty()) {
        source.instance = source.entry->material;
        if (mesh.instance) source.instance->ApplyOverrides(*mesh.instance);
        if (!mesh.layers.empty()) source.instance->pipeline.pass = PipelineKey::Pass::LayeredBase;
    }
    source.layers = mesh.layers;
    const auto& texturePath = mesh.materialAssetPath.empty() && (!mesh.instance || !mesh.instance->albedo)
        ? mesh.textureAssetPath : source.Values().albedo;
    if (m_resources && (texturePath != mesh.requestedTexturePath ||
        (mesh.textureResource && mesh.textureResource->state == ResourceState::Failed &&
         mesh.textureRevision != m_materialRevision))) {
        mesh.textureResource = RequestTexture(texturePath);
        mesh.requestedTexturePath = texturePath;
        mesh.textureRevision = m_materialRevision;
    }
    source.texture = mesh.textureResource;
}

ResourceHandle RenderSystem::RequestTexture(const std::string& path) {
    if (!m_resources || path.empty()) return {};
    auto [it, inserted] = m_textures.try_emplace(path);
    if (inserted) it->second = m_resources->Request(path, ResourceKind::Texture);
    return it->second;
}

bool RenderSystem::ResolveMaps(const Material& material, MaterialTextures& textures) {
    bool ready = true;
    for (size_t i = 0; i < SurfaceMapCount; ++i) {
        const auto texture = RequestTexture(material.maps[i]);
        if (!texture) continue;
        if (texture->state == ResourceState::Ready) textures.maps[i] = texture->gpu;
        else {
            if (texture->state == ResourceState::Failed) ReportMaterialError(material.maps[i], texture->error);
            ready = false;
        }
    }
    return ready;
}

size_t RenderSystem::DrawSurface(const DrawSource& source, const std::shared_ptr<GpuAsset>& geometry,
    std::vector<PreparedObject>& objects) {
    static const Material defaultMaterial;
    const auto& entry = *source.entry;
    if (!entry.error.empty()) ReportMaterialError(entry.path, entry.error);
    if (source.texture && source.texture->state == ResourceState::Failed)
        ReportMaterialError(source.texture->path, source.texture->error);

    auto& object = objects.front();
    const bool fallback = source.Fallback();
    if (fallback) object.color = {1, 0.2f, 0.8f, 1};
    MaterialTextures textures;
    if (!fallback) {
        if (source.texture && source.texture->state == ResourceState::Ready) textures.albedo = source.texture->gpu;
        ResolveMaps(source.Values(), textures);
    }
    const auto& error = m_renderer->BindMaterial(object, fallback ? defaultMaterial : source.Values(), textures);
    if (!error.empty()) ReportMaterialError(entry.path, error);
    m_renderer->DrawInstances(source.primitive, geometry, objects);
    if (fallback || !error.empty()) return 1;

    size_t draws = 1;
    for (const auto& layer : source.layers) {
        if (layer.opacity <= 0) continue;
        const auto& overlay = m_materials.Resolve(layer.materialAssetPath);
        if (!overlay.error.empty()) {
            ReportMaterialError(overlay.path, overlay.error);
            continue;
        }
        Material material = overlay.material;
        if (layer.instance) material.ApplyOverrides(*layer.instance);
        const auto texture = RequestTexture(material.albedo);
        if (texture && texture->state != ResourceState::Ready) {
            if (texture->state == ResourceState::Failed) ReportMaterialError(material.albedo, texture->error);
            continue;
        }
        MaterialTextures layerTextures;
        if (texture) layerTextures.albedo = texture->gpu;
        if (!ResolveMaps(material, layerTextures)) continue;
        material.pipeline.pass = PipelineKey::Pass::Overlay;
        material.pipeline.depthTest = source.Values().pipeline.depthTest;
        material.pipeline.depthWrite = false;
        const auto& layerError = m_renderer->BindMaterial(object, material, layerTextures, layer.opacity);
        if (!layerError.empty()) {
            ReportMaterialError(overlay.path, layerError);
            continue;
        }
        m_renderer->DrawInstances(source.primitive, geometry, objects);
        ++draws;
    }
    return draws;
}

void RenderSystem::DrawMaterialPreview(MeshRenderer& mesh, ResourceUploader& uploader,
    float yaw, float pitch, const XMFLOAT3& eye) {
    ZoneScopedN("Render.PreviewSphere");
    if (!m_previewSphere) {
        m_previewSphere = uploader.Upload(PreviewSphere());
        m_previewFloor = uploader.Upload(PreviewFloor());
    }
    DrawSource source;
    ResolveMaterial(mesh, source);
    if (!m_previewSphere->IsReady() || !m_previewFloor->IsReady()) return;

    const auto view = XMMatrixLookAtLH(XMLoadFloat3(&eye),
        XMVectorZero(), XMVectorSet(0, 1, 0, 0));
    const auto projection = XMMatrixPerspectiveFovLH(XMConvertToRadians(35.0f), 1.0f, 0.1f, 50.0f);
    const auto viewProjection = StoreMatrix(view * projection);
    PreparedObject object{IdentityMatrix(), viewProjection, {1, 1, 1, 1}};
    Material floor;
    floor.lighting = 0;
    m_renderer->BindMaterial(object, floor, {});
    m_batch.assign(1, object);
    m_renderer->DrawInstances(PrimitiveType::Quad, m_previewFloor, m_batch);

    object.world = StoreMatrix(XMMatrixRotationRollPitchYaw(pitch, yaw, 0));
    object.worldViewProjection = MultiplyMatrix(object.world, viewProjection);
    object.color = {mesh.color.x, mesh.color.y, mesh.color.z, mesh.color.w};
    m_batch.front() = object;
    DrawSurface(source, m_previewSphere, m_batch);
    m_renderer->ResetMaterialBinding();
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
            auto& source = m_drawSources[i];
            ResolveMaterial(*mesh, source);
            if (m_resources && mesh->meshAssetPath != mesh->requestedMeshPath) {
                mesh->meshResource = m_resources->Request(mesh->meshAssetPath, ResourceKind::Mesh);
                mesh->requestedMeshPath = mesh->meshAssetPath;
            }
            object.visible = mesh->visible;
            object.color = {mesh->color.x, mesh->color.y, mesh->color.z, mesh->color.w};
            const bool drawsMesh = mesh->meshResource && mesh->meshResource->state == ResourceState::Ready;
            source.primitive = mesh->primitiveType;
            source.mesh = mesh->meshResource;
            source.drawsMesh = drawsMesh;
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
        return instancing && item.layers.empty() && !item.instance && !item.Fallback() && key.shader.empty() &&
            !key.Blends() && key.depthTest && key.depthWrite;
    };
    {
        ZoneScopedN("Render.BuildDrawList");
        m_order.clear();
        culled = 0;
        for (size_t i = 0; i < m_snapshot.size(); ++i) {
            if (m_visible[i]) m_order.push_back(i);
            else if (m_snapshot[i].visible) ++culled;
        }
        const auto opaqueEnd = std::stable_partition(m_order.begin(), m_order.end(), [&](size_t index) {
            const auto& source = m_drawSources[index];
            return !source.Values().pipeline.Blends() || source.Fallback();
        });
        // The depth buffer must contain opaque surfaces before alpha blending starts.
        const auto centerDepth = [&](size_t index) {
            const auto& matrix = m_prepared[index].worldViewProjection;
            const auto& source = m_drawSources[index];
            float z = matrix[14], w = matrix[15];
            if (source.drawsMesh && source.mesh->bounds) {
                const auto& bounds = *source.mesh->bounds;
                for (size_t axis = 0; axis < 3; ++axis) {
                    const float center = 0.5f * bounds.minimum[axis] + 0.5f * bounds.maximum[axis];
                    z += center * matrix[axis * 4 + 2];
                    w += center * matrix[axis * 4 + 3];
                }
            }
            return w > 0 && std::isfinite(z) && std::isfinite(w) ? std::clamp(z / w, 0.0f, 1.0f) : 0.0f;
        };
        std::stable_sort(opaqueEnd, m_order.end(), [&](size_t a, size_t b) {
            return centerDepth(a) > centerDepth(b);
        });

        const auto opaqueCount = static_cast<size_t>(opaqueEnd - m_order.begin());
        for (size_t first = 0; first < opaqueCount;) {
            if (!canGroup(m_order[first])) { ++first; continue; }
            size_t end = first + 1;
            while (end < opaqueCount && canGroup(m_order[end])) ++end;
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
            m_batch.clear();
            m_batch.push_back(m_prepared[i]);
            if (canGroup(i)) {
                while (pos < m_order.size() && canGroup(m_order[pos]) && batchKey(i) == batchKey(m_order[pos]))
                    m_batch.push_back(m_prepared[m_order[pos++]]);
            }
            drawCalls += DrawSurface(source, source.drawsMesh ? source.mesh->gpu : nullptr, m_batch);
            m_lastRenderedCount += static_cast<int>(m_batch.size());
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
    const auto hit = TraceViewport(world, u, v);
    if (!hit) return std::nullopt;
    return hit->entity;
}

std::optional<ViewportHit> RenderSystem::TraceViewport(const World& world, float u, float v) const {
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
    if (selected == NULL_ENTITY) {
        // A drop in empty space uses the ground plane, or a point in front of a level camera.
        const float dy = XMVectorGetY(direction);
        const float ground = std::abs(dy) > 1e-6f ? -XMVectorGetY(origin) / dy : -1;
        nearest = ground > 0 && ground < nearest ? ground : std::min(nearest, 5.0f);
    }
    ViewportHit result{selected};
    XMStoreFloat3(&result.position, origin + direction * nearest);
    return result;
}
