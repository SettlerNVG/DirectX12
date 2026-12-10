#include "World.h"
#include "../Components/Hierarchy.h"
#include "../Utils/Logger.h"
#include <algorithm>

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
