#include "AudioScene.h"
#include "../Components/Transform.h"
#include "../Components/Camera.h"
#include "../Components/Hierarchy.h"
#include "../Components/MeshRenderer.h"
#include "../ECS/World.h"
#include <algorithm>
#include <cmath>

namespace {
AudioPoint Position(const World& world, Entity entity) {
    const auto p = WorldPosition(world, entity);
    return {p.x, p.y, p.z};
}
}

void AudioScene::Stop() {
    engine.StopAll();
    active = gateOpen = false;
    beacon = NULL_ENTITY;
    signal = 0;
    owners.clear();
}

void AudioScene::Update(World& world, Entity camera, bool playing, float movement, bool pulse, bool toggleGate) {
    if (generation != world.GetSceneGeneration() || (!playing && active)) {
        if (active) Stop();
        generation = world.GetSceneGeneration();
    }
    if (!playing || (!active && world.GetEntitiesWith<AudioEmitter>().empty())) {
        engine.Update();
        return;
    }
    const auto* listener = world.GetComponent<Transform>(camera);
    const auto* view = world.GetComponent<Camera>(camera);
    if (!view || !listener) {
        if (active) Stop();
        engine.Update();
        return;
    }
    DirectX::XMFLOAT3 right;
    DirectX::XMStoreFloat3(&right, view->GetRight());
    engine.SetListener({listener->position.x, listener->position.y, listener->position.z}, {right.x, right.y, right.z});
    for (auto id : owners) {
        if (!world.GetComponent<AudioEmitter>(id) || !world.GetComponent<Transform>(id))
            engine.StopOwner(id);
    }
    owners = world.GetEntitiesWith<AudioEmitter, Transform>();
    engine.ClearObstacle();
    beacon = NULL_ENTITY;
    gateOpen = false;
    for (auto id : world.GetEntitiesWith<AudioGate, Transform>()) {
        auto& gate = *world.GetComponent<AudioGate>(id);
        const auto& transform = *world.GetComponent<Transform>(id);
        if (toggleGate) gate.open = !gate.open;
        gateOpen = gate.open;
        if (auto* mesh = world.GetComponent<MeshRenderer>(id)) mesh->visible = !gate.open;
        if (!gate.open) engine.SetObstacle(Position(world, id), {
            std::abs(transform.scale.x) * .5f, std::abs(transform.scale.y) * .5f, std::abs(transform.scale.z) * .5f});
    }
    for (auto id : owners) {
        const auto& emitter = *world.GetComponent<AudioEmitter>(id);
        auto& transform = *world.GetComponent<Transform>(id);
        if (emitter.action == AudioEmitter::Action::Pulse) {
            beacon = id;
            transform.position.x = std::clamp(transform.position.x + movement, -8.f, 8.f);
        }
        const auto position = Position(world, id);
        if (emitter.action == AudioEmitter::Action::Pulse) {
            if (pulse) signal = engine.Play(id, emitter.sound, position);
            if (auto* mesh = world.GetComponent<MeshRenderer>(id))
                mesh->color = engine.Playing(signal) ? DirectX::XMFLOAT4(1, 1, 1, 1) : DirectX::XMFLOAT4(.2f, .85f, 1, 1);
        }
        engine.Move(id, position);
        if ((!active && emitter.action == AudioEmitter::Action::Start) ||
            (toggleGate && emitter.action == AudioEmitter::Action::Gate))
            engine.Play(id, emitter.sound, position);
    }
    if (owners.empty()) Stop();
    else active = true;
    engine.Update();
}

void AudioScene::Stress(World& world) {
    if (!active || !beacon) return;
    const auto* emitter = world.GetComponent<AudioEmitter>(beacon);
    const auto* transform = world.GetComponent<Transform>(beacon);
    if (!emitter || !transform) return;
    auto sound = emitter->sound;
    sound.priority = 0;
    sound.gain = .05f;
    const auto position = Position(world, beacon);
    for (size_t i = 0; i < 32; ++i) engine.Play(beacon, sound, position);
    signal = engine.Play(beacon, emitter->sound, position);
}

void AudioScene::RemoveBeacon(World& world) {
    if (!active || !beacon) return;
    engine.StopOwner(beacon);
    world.DestroyEntity(beacon);
    beacon = NULL_ENTITY;
}
