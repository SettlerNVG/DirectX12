#pragma once

#include "SceneLoader.h"
#include "../Components/Camera.h"
#include "../Components/Collider.h"
#include "../Components/MeshRenderer.h"
#include "../Components/Rigidbody.h"
#include "../Components/Tag.h"
#include "../Components/Transform.h"
#include "../ECS/World.h"

inline Entity CreateSceneEntity(World& world, const SceneEntityData& source) {
    const Entity entity = world.CreateEntity();
    try {
        world.AddComponent(entity, Tag(source.tag));
        if (source.transform) {
            const auto& t = *source.transform;
            world.AddComponent(entity, Transform(DirectX::XMFLOAT3(t.position.data()),
                DirectX::XMFLOAT3(t.rotation.data()), DirectX::XMFLOAT3(t.scale.data())));
        }
        if (source.mesh) {
            const auto& m = *source.mesh;
            MeshRenderer mesh(static_cast<PrimitiveType>(m.primitive), DirectX::XMFLOAT4(m.color.data()));
            mesh.visible = m.visible;
            mesh.meshAssetPath = m.mesh;
            mesh.textureAssetPath = m.texture;
            mesh.shaderAssetPath = m.shader;
            mesh.materialAssetPath = m.material;
            mesh.instance = m.instance;
            mesh.layers = m.layers;
            world.AddComponent(entity, mesh);
        }
        if (source.rigidbody) {
            const auto& r = *source.rigidbody;
            Rigidbody body;
            body.mass = r.mass;
            body.useGravity = r.gravity;
            body.isKinematic = r.kinematic;
            body.velocity = DirectX::XMFLOAT3(r.velocity.data());
            world.AddComponent(entity, body);
        }
        if (source.collider) {
            const auto& c = *source.collider;
            Collider collider;
            collider.type = static_cast<ColliderType>(c.type);
            collider.isTrigger = c.trigger;
            collider.halfExtents = DirectX::XMFLOAT3(c.halfExtents.data());
            collider.offset = DirectX::XMFLOAT3(c.offset.data());
            world.AddComponent(entity, collider);
        }
        if (source.camera) {
            const auto& c = *source.camera;
            Camera camera;
            camera.fov = c.fov;
            camera.nearPlane = c.nearPlane;
            camera.farPlane = c.farPlane;
            camera.aspectRatio = c.aspect;
            camera.yaw = c.yaw;
            camera.pitch = c.pitch;
            camera.isActive = c.active;
            world.AddComponent(entity, camera);
        }
        if (source.emitter) world.AddComponent(entity, *source.emitter);
        if (source.audioGate) world.AddComponent(entity, AudioGate{});
        if (!source.scripts.empty()) world.AddComponent(entity, source.scripts);
    } catch (...) {
        world.DestroyEntity(entity);
        throw;
    }
    return entity;
}
