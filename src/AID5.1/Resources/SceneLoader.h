#pragma once
#include "AssetData.h"
#include "../Audio/AudioScene.h"
#include "../Rendering/Material.h"
#include "../Components/ScriptBehavior.h"
#include <optional>

struct SceneTransform { std::array<float, 3> position{}, rotation{}, scale{1,1,1}; };
struct SceneMesh {
    int primitive = 0;
    bool visible = true;
    std::array<float, 4> color{1,1,1,1};
    std::string mesh, texture, shader, material;
    std::optional<MaterialOverrides> instance;
    std::vector<MaterialLayer> layers;
};
struct SceneRigidbody { float mass = 1; bool gravity = true, kinematic = false; std::array<float, 3> velocity{}; };
struct SceneCollider { int type = 0; bool trigger = false; std::array<float, 3> halfExtents{0.5f,0.5f,0.5f}, offset{}; };
struct SceneCamera { float fov = 0.785398f, nearPlane = 0.1f, farPlane = 1000, aspect = 1.77778f, yaw = 1.570796f, pitch = 0; bool active = true; };
struct SceneEntityData {
    uint32_t id = 0, parent = 0;
    std::string tag = "Unnamed";
    std::optional<SceneTransform> transform;
    std::optional<SceneMesh> mesh;
    std::optional<SceneRigidbody> rigidbody;
    std::optional<SceneCollider> collider;
    std::optional<SceneCamera> camera;
    ScriptBehaviors scripts;
    std::optional<AudioEmitter> emitter;
    bool audioGate = false;
};
struct SceneDocument {
    std::vector<SceneEntityData> entities;
    bool hasCamera = false;
    std::string name = "Untitled";
};
SceneDocument LoadSceneDocument(const std::string& path, const CancelCheck& cancelled = {});
