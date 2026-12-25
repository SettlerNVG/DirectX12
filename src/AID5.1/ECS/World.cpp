#include "World.h"
#include "../Components/Hierarchy.h"
#include "../Components/Transform.h"
#include "../Utils/Logger.h"
#include <algorithm>
#include <stdexcept>

DirectX::XMMATRIX ParentMatrix(const World& world, Entity entity) {
    auto matrix = DirectX::XMMatrixIdentity();
    for (size_t depth = 0; depth < world.GetAllEntities().size(); ++depth) {
        const auto* link = world.GetComponent<Hierarchy>(entity);
        if (!link || !link->HasParent()) break;
        entity = link->parent;
        if (const auto* transform = world.GetComponent<Transform>(entity)) matrix *= transform->GetMatrix();
    }
    return matrix;
}

DirectX::XMFLOAT3 WorldPosition(const World& world, Entity entity) {
    const auto* transform = world.GetComponent<Transform>(entity);
    if (!transform) return {};
    DirectX::XMFLOAT3 result;
    DirectX::XMStoreFloat3(&result, DirectX::XMVector3TransformCoord(
        DirectX::XMLoadFloat3(&transform->position), ParentMatrix(world, entity)));
    return result;
}

World::World() 
    : m_nextEntityId(1) {
    LOG_INFO("World created");
}

World::~World() {
    Clear();
    LOG_INFO("World destroyed");
}

Entity World::CreateEntity() {
    Entity entity = m_nextEntityId++;
    m_entities.push_back(entity);
    return entity;
}

void World::DestroyEntity(Entity entity) {
    if (const auto* hierarchy = GetComponent<Hierarchy>(entity)) {
        if (auto* parent = GetComponent<Hierarchy>(hierarchy->parent)) parent->RemoveChild(entity);
    }
    if (const auto links = m_components.find(typeid(Hierarchy)); links != m_components.end()) {
        for (auto& [id, component] : links->second) {
            auto* hierarchy = std::any_cast<Hierarchy>(&component);
            if (hierarchy && hierarchy->parent == entity) hierarchy->parent = NULL_ENTITY;
        }
    }
    // Удаляем все компоненты этой сущности
    for (auto& [typeIndex, componentMap] : m_components) {
        componentMap.erase(entity);
    }
    
    // Удаляем сущность из списка
    auto it = std::find(m_entities.begin(), m_entities.end(), entity);
    if (it != m_entities.end()) {
        m_entities.erase(it);
    }
}

bool World::IsEntityValid(Entity entity) const {
    return std::find(m_entities.begin(), m_entities.end(), entity) != m_entities.end();
}

World::RemovedEntity World::ExtractEntity(Entity entity) {
    const auto position = std::find(m_entities.begin(), m_entities.end(), entity);
    if (position == m_entities.end()) throw std::invalid_argument("Cannot extract a missing entity");
    RemovedEntity removed{entity, static_cast<size_t>(position - m_entities.begin()), {}, {}, {}};
    for (const auto& [type, components] : m_components) {
        const auto component = components.find(entity);
        if (component != components.end()) removed.components.emplace_back(type, component->second);
    }

    const auto& hierarchies = std::as_const(*this).GetComponentMap<Hierarchy>();
    if (const auto* hierarchy = std::as_const(*this).GetComponent<Hierarchy>(entity)) {
        if (const auto* parent = std::as_const(*this).GetComponent<Hierarchy>(hierarchy->parent)) {
            const auto child = std::find(parent->children.begin(), parent->children.end(), entity);
            if (child != parent->children.end()) removed.indexInParent = child - parent->children.begin();
        }
    }
    for (const auto& [child, component] : hierarchies) {
        if (std::any_cast<const Hierarchy&>(component).parent == entity) removed.detachedChildren.push_back(child);
    }
    DestroyEntity(entity);
    return removed;
}

void World::RestoreEntity(const RemovedEntity& entity) {
    if (IsEntityValid(entity.id)) throw std::invalid_argument("Entity ID is already in use");

    m_entities.insert(m_entities.begin() + std::min(entity.index, m_entities.size()), entity.id);
    try {
        for (const auto& [type, component] : entity.components) m_components[type].emplace(entity.id, component);
        if (const auto* hierarchy = std::as_const(*this).GetComponent<Hierarchy>(entity.id); hierarchy && entity.indexInParent) {
            if (auto* parent = GetComponent<Hierarchy>(hierarchy->parent)) {
                parent->children.insert(parent->children.begin() + std::min(*entity.indexInParent, parent->children.size()), entity.id);
            }
        }
        for (Entity id : entity.detachedChildren) {
            if (auto* child = GetComponent<Hierarchy>(id); child && !child->HasParent()) child->parent = entity.id;
        }
    } catch (...) {
        DestroyEntity(entity.id);
        throw;
    }
}

void World::AddSystem(std::unique_ptr<System> system) {
    m_systems.push_back(std::move(system));
}

void World::UpdateSystems(float deltaTime) {
    for (auto& system : m_systems) {
        system->Update(this, deltaTime);
    }
}

void World::Clear() {
    ++m_sceneGeneration;
    m_systems.clear();
    m_components.clear();
    m_entities.clear();
    m_nextEntityId = 1;
}

void World::SwapScene(World& other) {
    ++m_sceneGeneration;
    ++other.m_sceneGeneration;
    std::swap(m_nextEntityId, other.m_nextEntityId);
    m_entities.swap(other.m_entities);
    m_components.swap(other.m_components);
}

void World::CopySceneTo(World& other) const {
    ++other.m_sceneGeneration;
    other.m_nextEntityId = m_nextEntityId;
    other.m_entities = m_entities;
    other.m_components = m_components;
}
