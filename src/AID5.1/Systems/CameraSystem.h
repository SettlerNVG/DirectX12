#pragma once

#include "../ECS/Entity.h"
#include "../ECS/System.h"
#include "../Rendering/RenderAdapter.h"
#include <Windows.h>

class World;

// Система управления камерой с использованием InputManager
class CameraSystem : public System {
public:
    CameraSystem(RenderAdapter* renderer, HWND hwnd);
    ~CameraSystem() override;
    
    void Update(World* world, float deltaTime) override;
    Entity ActiveCamera() const { return m_activeCamera; }
    void SetNavigation(bool allowed, bool hovered) { m_navigationAllowed = allowed; m_viewportHovered = hovered; }

private:
    void HandleInput(World* world, Entity cameraEntity, float deltaTime);
    void UpdateViewProjection(World* world, Entity cameraEntity);
    
    RenderAdapter* m_renderer;
    HWND m_hwnd;
    
    // Для управления мышью
    Entity m_activeCamera = NULL_ENTITY;
    bool m_mouseCaptured;
    bool m_navigationAllowed = false;
    bool m_viewportHovered = false;
};
