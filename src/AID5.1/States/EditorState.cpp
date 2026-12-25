#include "EditorState.h"
#include "../ECS/World.h"
#include "../Physics/PhysicsSystem.h"
#include "../Systems/RenderSystem.h"
#include "../Systems/CameraSystem.h"
#include "../Input/InputManager.h"
#include "../Components/Transform.h"
#include "../Components/Tag.h"
#include "../Components/MeshRenderer.h"
#include "../Components/Rigidbody.h"
#include "../Components/Collider.h"
#include "../Components/Camera.h"
#include "../Components/Hierarchy.h"
#include "../Profiling/Profiler.h"
#include "../Scripting/ScriptSystem.h"
#include <filesystem>
#include <algorithm>
#include <cmath>
#include "../Resources/ResourceCatalog.h"
#include "../Utils/Logger.h"

// Dear ImGui
#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx12.h>

// Forward declare the Win32 message handler from imgui_impl_win32.cpp
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

EditorState::EditorState()
    : m_renderer(nullptr)
    , m_initialized(false)
    , m_editorCameraEntity(0) {
}

EditorState::~EditorState() {
    if (m_initialized) {
        OnExit();
    }
}

bool EditorState::Initialize(HWND hwnd, RenderAdapter* renderer, JobSystem* jobs, ResourceManager* resources, const RuntimeOptions& options) {
    LOG_INFO("Initializing EditorState...");
    
    m_renderer = renderer;
    m_jobs = jobs; m_resources = resources; m_options = options;
    
    // Создаем ECS мир
    m_world = std::make_unique<World>();
    
    // Создаем системы с правильными конструкторами
    m_physicsSystem = std::make_unique<PhysicsSystem>();
    m_renderSystem = std::make_unique<RenderSystem>(renderer, jobs, resources);
    m_renderSystem->SetParallel(!options.baseline && !options.serialRenderPreparation);
    // Keep the original workload for the Lab 1 comparison.
    if (!options.benchmarkOutput.empty() && !options.materialBenchmark) {
        m_renderSystem->culling = false;
        m_renderSystem->instancing = false;
        m_renderSystem->parallelRecording = false;
    }
    m_cameraSystem = std::make_unique<CameraSystem>(renderer, hwnd);
    m_inputManager = &InputManager::GetInstance(); // Singleton
    
    // Инициализируем InputManager
    m_inputManager->Initialize(hwnd);
    
    // Добавляем системы в мир
    // Примечание: системы не имеют Initialize метода, они инициализируются в конструкторе
    
    // Создаем редактор
    m_editorGUI = std::make_unique<EditorGUI>();
    if (options.benchmarkOutput.empty() && !options.entities) {
        m_audio = std::make_unique<AudioScene>(*jobs);
        m_editorGUI->SetAudio(*m_audio);
    }
    if (!options.entities && options.benchmarkOutput.empty()) {
        m_scripts = std::make_unique<ScriptSystem>(*jobs, [this, hwnd](const std::string& key) {
            if (GetForegroundWindow() != hwnd || ImGui::GetIO().WantTextInput) return false;
            if (key == "left") return m_inputManager->IsKeyPressed(KeyCode::Left);
            if (key == "right") return m_inputManager->IsKeyPressed(KeyCode::Right);
            if (key == "up") return m_inputManager->IsKeyPressed(KeyCode::Up);
            if (key == "down") return m_inputManager->IsKeyPressed(KeyCode::Down);
            return false;
        });
        m_editorGUI->SetScripting(*m_scripts);
    }
    const auto showcaseModels = m_scripts ? (m_scripts->AssetRoot() / "models").u8string() : std::string{};
    ResourceCatalog::GetInstance().Initialize(*jobs, ".", showcaseModels);
    ResourceCatalog::GetInstance().Refresh();
    m_editorGUI->SetLabServices(jobs, resources, m_renderSystem.get(), options.benchmarkOutput.empty());
    m_editorGUI->SetDemoActions([this] { QueueDemoResources(); }, [this](size_t count) { CreateBenchmarkScene(count); });
    if (!m_editorGUI->Initialize(hwnd, renderer)) {
        LOG_ERROR("Failed to initialize EditorGUI");
        return false;
    }
    
    // Создаем тестовую сцену
    CreateTestScene();
    if (options.entities) CreateBenchmarkScene(options.entities);
    else if (m_scripts) m_editorGUI->OpenShowcase(m_world.get());
    
    m_initialized = true;
    LOG_INFO("EditorState initialized successfully");
    return true;
}

void EditorState::OnEnter() {
    LOG_INFO("Entering EditorState");
}

void EditorState::OnExit() {
    LOG_INFO("Exiting EditorState");
    m_scripts.reset();
    if (m_editorGUI) {
        m_editorGUI->Shutdown();
        m_editorGUI.reset();
    }
    m_audio.reset();
    
    // InputManager - singleton, не удаляем
    m_inputManager = nullptr;
    
    // Системы удаляются автоматически через unique_ptr
    m_cameraSystem.reset();
    m_renderSystem.reset();
    m_physicsSystem.reset();
    
    m_world.reset();
    m_initialized = false;
}

void EditorState::Update(float deltaTime) {
    ZoneScopedN("Editor.Update");
    if (!m_initialized) return;
    
    // Обновляем ввод
    m_inputManager->Update();
    ResourceCatalog::GetInstance().Pump();
    if (!m_options.materialBenchmark && m_options.entities && !m_demoQueued && m_frame >= m_options.loadFrame) {
        ZoneScopedN("Benchmark.RequestResourceBatch");
        QueueDemoResources();
    }
    ++m_frame;
    
    // Обновляем редактор
    if (m_scripts) m_scripts->PumpReload(*m_world);
    if (m_options.benchmarkOutput.empty()) m_renderSystem->PollMaterials();
    m_editorGUI->Update(m_world.get(), deltaTime);
    UpdateCameraAspectFromViewport();
    
    // Обновляем системы в зависимости от режима редактора
    UpdateSystems(deltaTime);
}

void EditorState::Render() {
    if (!m_initialized) return;
    
    // Рендер система не имеет отдельного Render метода
    // Рендеринг происходит в Update
    
    // Рендерим интерфейс редактора
    RenderScene();
    m_editorGUI->Render();
}

bool EditorState::HandleWindowMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (!m_initialized) return false;
    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE && m_editorGUI->IsPlayMode()) {
        m_editorGUI->StopPlay();
        return true;
    }
    
    // Передаем сообщение в ImGui
    return ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
}

void EditorState::CreateTestScene() {
    LOG_INFO("Creating test scene for editor...");
    
    // Создаем камеру редактора
    m_editorCameraEntity = m_world->CreateEntity();
    
    Transform cameraTransform;
    cameraTransform.position = { 0.0f, 5.0f, 10.0f };
    cameraTransform.rotation = { DirectX::XMConvertToRadians(-20.0f), 0.0f, 0.0f };
    cameraTransform.scale = { 1.0f, 1.0f, 1.0f };
    m_world->AddComponent<Transform>(m_editorCameraEntity, cameraTransform);
    
    Camera camera;
    camera.fov = DirectX::XM_PIDIV4;
    camera.nearPlane = 0.1f;
    camera.farPlane = 1000.0f;
    camera.yaw = -DirectX::XM_PIDIV2;
    camera.pitch = DirectX::XMConvertToRadians(-20.0f);
    camera.isActive = true;
    m_world->AddComponent<Camera>(m_editorCameraEntity, camera);
    
    Tag cameraTag;
    cameraTag.name = "Editor Camera";
    m_world->AddComponent<Tag>(m_editorCameraEntity, cameraTag);
    
    // Создаем пол
    uint32_t groundEntity = m_world->CreateEntity();
    
    Transform groundTransform;
    groundTransform.position = { 0.0f, -1.0f, 0.0f };
    groundTransform.rotation = { 0.0f, 0.0f, 0.0f };
    groundTransform.scale = { 20.0f, 1.0f, 20.0f };
    m_world->AddComponent<Transform>(groundEntity, groundTransform);
    
    MeshRenderer groundMesh;
    groundMesh.primitiveType = PrimitiveType::Cube;
    groundMesh.color = { 0.5f, 0.5f, 0.5f, 1.0f };
    m_world->AddComponent<MeshRenderer>(groundEntity, groundMesh);
    
    Collider groundCollider;
    groundCollider.type = ColliderType::Box;
    groundCollider.halfExtents = { 20.0f, 1.0f, 20.0f };
    groundCollider.isTrigger = false;
    m_world->AddComponent<Collider>(groundEntity, groundCollider);
    
    Tag groundTag;
    groundTag.name = "Ground";
    m_world->AddComponent<Tag>(groundEntity, groundTag);
    
    // Создаем несколько тестовых кубов
    for (int i = 0; i < 5; ++i) {
        uint32_t cubeEntity = m_world->CreateEntity();
        
        Transform transform;
        transform.position = { static_cast<float>(i * 2 - 4), 2.0f + i * 2, 0.0f };
        transform.rotation = { 0.0f, DirectX::XMConvertToRadians(static_cast<float>(i * 45)), 0.0f };
        transform.scale = { 1.0f, 1.0f, 1.0f };
        m_world->AddComponent<Transform>(cubeEntity, transform);
        
        MeshRenderer mesh;
        mesh.primitiveType = PrimitiveType::Cube;
        mesh.color = { 
            0.2f + (i * 0.2f), 
            0.3f + (i * 0.15f), 
            0.8f - (i * 0.1f),
            1.0f
        };
        m_world->AddComponent<MeshRenderer>(cubeEntity, mesh);
        
        Rigidbody rigidbody;
        rigidbody.mass = 1.0f;
        rigidbody.useGravity = true;
        rigidbody.isKinematic = false;
        rigidbody.velocity = { 0.0f, 0.0f, 0.0f };
        m_world->AddComponent<Rigidbody>(cubeEntity, rigidbody);
        
        Collider collider;
        collider.type = ColliderType::Box;
        collider.halfExtents = { 1.0f, 1.0f, 1.0f };
        collider.isTrigger = false;
        m_world->AddComponent<Collider>(cubeEntity, collider);
        
        Tag tag;
        tag.name = "Test Cube " + std::to_string(i + 1);
        m_world->AddComponent<Tag>(cubeEntity, tag);
    }
    
    // Создаем сферу (используем куб, так как нет сферы в PrimitiveType)
    uint32_t sphereEntity = m_world->CreateEntity();
    
    Transform sphereTransform;
    sphereTransform.position = { 5.0f, 8.0f, 0.0f };
    sphereTransform.rotation = { 0.0f, 0.0f, 0.0f };
    sphereTransform.scale = { 1.5f, 1.5f, 1.5f };
    m_world->AddComponent<Transform>(sphereEntity, sphereTransform);
    
    MeshRenderer sphereMesh;
    sphereMesh.primitiveType = PrimitiveType::Cube; // Используем куб вместо сферы
    sphereMesh.color = { 1.0f, 0.2f, 0.2f, 1.0f };
    m_world->AddComponent<MeshRenderer>(sphereEntity, sphereMesh);
    
    Rigidbody sphereRigidbody;
    sphereRigidbody.mass = 2.0f;
    sphereRigidbody.useGravity = true;
    sphereRigidbody.isKinematic = false;
    sphereRigidbody.velocity = { -2.0f, 0.0f, 0.0f };
    m_world->AddComponent<Rigidbody>(sphereEntity, sphereRigidbody);
    
    Collider sphereCollider;
    sphereCollider.type = ColliderType::Sphere;
    sphereCollider.halfExtents = { 1.5f, 1.5f, 1.5f }; // Для сферы x = радиус
    sphereCollider.isTrigger = false;
    m_world->AddComponent<Collider>(sphereEntity, sphereCollider);
    
    Tag sphereTag;
    sphereTag.name = "Test Sphere";
    m_world->AddComponent<Tag>(sphereEntity, sphereTag);
    
    LOG_INFO("Test scene created successfully");
}

void EditorState::UpdateSystems(float deltaTime) {
    // Обновляем камеру всегда
    const bool playing = m_editorGUI->IsPlayMode();
    const bool audioGame = m_audio && playing && (m_audio->Active() || !m_world->GetEntitiesWith<AudioEmitter>().empty());
    const bool allowNavigation = m_options.benchmarkOutput.empty() && (!playing || audioGame) && !ImGui::GetIO().WantTextInput;
    m_cameraSystem->SetNavigation(allowNavigation, m_editorGUI->IsViewportHovered());
    m_cameraSystem->Update(m_world.get(), deltaTime);
    
    // Обновляем физику только в Play режиме
    if (m_editorGUI->IsPlayMode()) {
        if (m_scripts) m_scripts->Update(deltaTime);
        m_physicsSystem->Update(m_world.get(), deltaTime);
    }
    
    if (m_audio) {
        const auto& io = ImGui::GetIO();
        const bool keyboard = audioGame && !io.WantTextInput && GetForegroundWindow() == m_inputManager->GetWindowHandle();
        const int right = keyboard && ImGui::IsKeyDown(ImGuiKey_RightArrow);
        const int left = keyboard && ImGui::IsKeyDown(ImGuiKey_LeftArrow);
        m_audio->Update(*m_world, m_cameraSystem->ActiveCamera(), playing,
            (right - left) * std::min(deltaTime, .1f) * 4.f,
            keyboard && ImGui::IsKeyPressed(ImGuiKey_Space, false),
            keyboard && ImGui::IsKeyPressed(ImGuiKey_G, false));
    }

    // Рендер система обновляется всегда для отображения изменений
    if (m_editorGUI) {
        m_editorGUI->SetRuntimeStats(
            m_renderSystem ? m_renderSystem->GetLastRenderedCount() : 0,
            m_physicsSystem ? m_physicsSystem->GetActiveCollisionCount() : 0);
    }
}

void EditorState::RenderScene() {
    if (!m_world || !m_renderSystem || !m_renderer) {
        return;
    }
    m_resources->Pump();

    if (!m_editorGUI->HasViewportRect()) return;
    m_renderer->SetViewportRect(
        m_editorGUI->GetViewportX(),
        m_editorGUI->GetViewportY(),
        m_editorGUI->GetViewportWidth(),
        m_editorGUI->GetViewportHeight());

    m_renderSystem->Update(m_world.get(), 0.0f);
    m_renderer->ResetViewportRect();
}

void EditorState::UpdateCameraAspectFromViewport() {
    if (!m_editorGUI || !m_world || !m_editorGUI->HasViewportRect()) {
        return;
    }

    auto entities = m_world->GetEntitiesWith<Camera>();
    for (Entity entity : entities) {
        auto* camera = m_world->GetComponent<Camera>(entity);
        if (camera && camera->isActive) {
            camera->aspectRatio = m_editorGUI->GetViewportAspectRatio();
            break;
        }
    }
}

double EditorState::GetPrepareMs() const { return m_renderSystem ? m_renderSystem->GetPrepareMs() : 0; }
void EditorState::CancelBackgroundWork() {
    if (m_audio) m_audio->engine.Shutdown();
    if (m_editorGUI) m_editorGUI->CancelBackgroundWork();
}
double EditorState::GetSnapshotMs() const { return m_renderSystem ? m_renderSystem->GetSnapshotMs() : 0; }
double EditorState::GetSubmitMs() const { return m_renderSystem ? m_renderSystem->GetSubmitMs() : 0; }

void EditorState::CreateBenchmarkScene(size_t count) {
    m_world->Clear();
    m_editorCameraEntity = m_world->CreateEntity();
    Transform cameraTransform; cameraTransform.position = {0, 35, -70};
    m_world->AddComponent(m_editorCameraEntity, cameraTransform);
    Camera camera; camera.yaw = DirectX::XM_PIDIV2; camera.pitch = -0.3f; camera.farPlane = 2000;
    m_world->AddComponent(m_editorCameraEntity, camera); m_world->AddComponent(m_editorCameraEntity, Tag("Benchmark Camera"));
    const size_t side = static_cast<size_t>(std::ceil(std::sqrt(static_cast<double>(count))));
    Entity parent = NULL_ENTITY;
    const auto materials = m_options.materialBenchmark ? LocateRenderAssets() / "Materials" : std::filesystem::path{};
    const auto checker = (materials / "Checker.mat").u8string();
    const auto amber = (materials / "Amber.mat").u8string();
    for (size_t i = 0; i < count; ++i) {
        const Entity entity = m_world->CreateEntity();
        Transform transform;
        transform.position = {static_cast<float>(i % side) * 1.2f - static_cast<float>(side) * 0.6f, 0, static_cast<float>(i / side) * 1.2f};
        transform.rotation = {0.02f * float(i % 11), 0.1f * float(i % 7), 0};
        transform.scale = {0.6f, 0.6f, 0.6f};
        if (i % 16 == 0) parent = entity;
        else {
            m_world->AddComponent(entity, Hierarchy(parent));
            transform.position = {1.2f * static_cast<float>(i % 16), 0.1f * float(i % 3), 0};
        }
        m_world->AddComponent(entity, transform);
        MeshRenderer mesh(PrimitiveType::Cube, {0.3f + 0.05f * float(i % 9), 0.55f, 0.8f, 1});
        if (m_options.materialBenchmark) {
            mesh.materialAssetPath = i % 2 ? checker : amber;
            mesh.color = {1, 1, 1, 1};
        }
        m_world->AddComponent(entity, mesh);
        m_world->AddComponent(entity, Tag("Benchmark " + std::to_string(i)));
    }
    m_editorGUI->ClearEditHistory();
    m_editorGUI->ClearSelection();
}

void EditorState::QueueDemoResources() {
    namespace fs = std::filesystem;
    fs::path root = fs::current_path();
    while (!fs::exists(root / "src/Textures") && root.has_parent_path() && root != root.parent_path()) root = root.parent_path();
    const std::vector<std::string> modelDirs = {
        "Chapter 11 Stenciling/StencilDemo", "Chapter 17 Picking/Picking", "Chapter 20 Shadow Mapping/Shadows",
        "Chapter 21 Ambient Occlusion/Ssao", "Chapter 22 Quaternions/QuatDemo", "Chapter 8 Lighting/LitColumns"};
    const std::vector<std::string> textures = {"bricks.dds", "WoodCrate01.dds", "grass.dds", "stone.dds", "tile.dds", "water1.dds"};
    size_t index = 0;
    for (const auto& dir : modelDirs) for (const auto* name : {"skull.txt", "car.txt"}) {
        const Entity entity = m_world->CreateEntity();
        Transform transform; transform.position = {static_cast<float>(index % 6) * 5.0f - 12.0f, 3, static_cast<float>(index / 6) * 7.0f - 15.0f};
        transform.scale = {0.25f, 0.25f, 0.25f};
        MeshRenderer mesh(PrimitiveType::Cube, {1,1,1,1});
        mesh.meshAssetPath = (root / "src" / dir / "Models" / name).u8string();
        mesh.textureAssetPath = (root / "src/Textures" / textures[index % textures.size()]).u8string();
        m_world->AddComponent(entity, transform); m_world->AddComponent(entity, mesh);
        m_world->AddComponent(entity, Tag("Streaming " + std::to_string(index++)));
    }
    m_demoQueued = true;
}
