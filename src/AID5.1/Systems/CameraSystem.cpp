#include "CameraSystem.h"
#include "../ECS/World.h"
#include "../Components/Transform.h"
#include "../Components/Camera.h"
#include "../Utils/Logger.h"
#include <algorithm>

using namespace DirectX;

CameraSystem::CameraSystem(RenderAdapter* renderer, HWND hwnd)
    : m_renderer(renderer)
    , m_hwnd(hwnd)
    , m_mouseCaptured(false) {
    LOG_INFO("CameraSystem created");
}

CameraSystem::~CameraSystem() {
    if (m_mouseCaptured) ShowCursor(TRUE);
}

void CameraSystem::Update(World* world, float deltaTime) {
    const bool navigate = m_navigationAllowed && GetForegroundWindow() == m_hwnd &&
        (m_mouseCaptured || m_viewportHovered) && (GetAsyncKeyState(VK_RBUTTON) & 0x8000);
    if (m_mouseCaptured && !navigate) {
        m_mouseCaptured = false;
        ShowCursor(TRUE);
    }
    // Получаем все сущности с Transform и Camera
    m_activeCamera = NULL_ENTITY;
    auto entities = world->GetEntitiesWith<Transform, Camera>();
    
    for (Entity entity : entities) {
        auto* camera = world->GetComponent<Camera>(entity);
        
        if (!camera->isActive) {
            continue;
        }
        
        // Обработка ввода
        m_activeCamera = entity;
        if (navigate) HandleInput(world, entity, deltaTime);
        
        // Обновление матриц View и Projection
        UpdateViewProjection(world, entity);
        
        // Только одна активная камера
        break;
    }
}

void CameraSystem::HandleInput(World* world, Entity cameraEntity, float deltaTime) {
    auto* transform = world->GetComponent<Transform>(cameraEntity);
    auto* camera = world->GetComponent<Camera>(cameraEntity);
    
    if (!transform || !camera) {
        return;
    }
    
    RECT rect{};
    GetClientRect(m_hwnd, &rect);
    POINT center{rect.right / 2, rect.bottom / 2};
    ClientToScreen(m_hwnd, &center);

    if (!m_mouseCaptured) {
        m_mouseCaptured = true;
        ShowCursor(FALSE);
    } else {
        POINT mouse{};
        if (GetCursorPos(&mouse)) {
            camera->yaw -= (mouse.x - center.x) * camera->lookSpeed;
            camera->pitch -= (mouse.y - center.y) * camera->lookSpeed;
            const float maxPitch = XM_PIDIV2 - 0.01f;
            camera->pitch = std::clamp(camera->pitch, -maxPitch, maxPitch);
        }
    }
    SetCursorPos(center.x, center.y);

    // Управление WASD
    XMVECTOR forward = camera->GetForward();
    XMVECTOR right = camera->GetRight();
    XMVECTOR up = camera->GetUp();
    
    XMVECTOR movement = XMVectorZero();
    
    if (GetAsyncKeyState('W') & 0x8000) {
        movement = XMVectorAdd(movement, forward);
    }
    if (GetAsyncKeyState('S') & 0x8000) {
        movement = XMVectorSubtract(movement, forward);
    }
    if (GetAsyncKeyState('D') & 0x8000) {
        movement = XMVectorAdd(movement, right);
    }
    if (GetAsyncKeyState('A') & 0x8000) {
        movement = XMVectorSubtract(movement, right);
    }
    if (GetAsyncKeyState('E') & 0x8000) {
        movement = XMVectorAdd(movement, up);
    }
    if (GetAsyncKeyState('Q') & 0x8000) {
        movement = XMVectorSubtract(movement, up);
    }
    
    // Ускорение на Shift
    float speed = camera->moveSpeed;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) {
        speed *= 2.0f;
    }
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) speed *= 0.35f;
    
    // Нормализуем и применяем движение
    if (!XMVector3Equal(movement, XMVectorZero())) {
        movement = XMVector3Normalize(movement);
        movement = XMVectorScale(movement, speed * deltaTime);
        
        XMVECTOR pos = XMLoadFloat3(&transform->position);
        pos = XMVectorAdd(pos, movement);
        XMStoreFloat3(&transform->position, pos);
    }
}

void CameraSystem::UpdateViewProjection(World* world, Entity cameraEntity) {
    auto* transform = world->GetComponent<Transform>(cameraEntity);
    auto* camera = world->GetComponent<Camera>(cameraEntity);
    
    if (!transform || !camera) {
        return;
    }
    
    // Вычисляем матрицу вида
    XMVECTOR eye = XMLoadFloat3(&transform->position);
    XMVECTOR forward = camera->GetForward();
    XMVECTOR at = XMVectorAdd(eye, forward);
    XMVECTOR up = camera->GetUp();
    
    XMMATRIX viewMatrix = XMMatrixLookAtLH(eye, at, up);
    
    // Вычисляем матрицу проекции
    XMMATRIX projectionMatrix = XMMatrixPerspectiveFovLH(
        camera->fov,
        camera->aspectRatio,
        camera->nearPlane,
        camera->farPlane
    );
    
    // Устанавливаем матрицы в рендерер
    m_renderer->SetViewMatrix(viewMatrix);
    m_renderer->SetProjectionMatrix(projectionMatrix);
}
