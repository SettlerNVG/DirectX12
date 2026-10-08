#include "EditorGUI.h"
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
#include "../Resources/ResourceCatalog.h"
#include "../Utils/Logger.h"
#include "../Rendering/D3D12Adapter.h"

// Dear ImGui
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx12.h>

// ImGuizmo для 3D манипуляторов
#include <ImGuizmo.h>

// DirectX 12
#include <d3d12.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

EditorGUI::EditorGUI()
    : m_selectedEntity(0)
    , m_hasSelectedEntity(false)
    , m_isPlayMode(false)
    , m_gizmoOperation(GizmoOperation::Translate)
    , m_gizmoMode(GizmoMode::World)
    , m_useSnap(false)
    , m_frameTime(0.0f)
    , m_fps(0.0f)
    , m_frameCount(0)
    , m_fpsTimer(0.0f)
    , m_showSceneHierarchy(true)
    , m_showInspector(true)
    , m_showViewport(true)
    , m_showStatistics(true)
    , m_showAssetBrowser(false)
    , m_showConsole(false)
    , m_showDemo(false)
    , m_viewportFocused(false)
    , m_viewportHovered(false)
    , m_viewportX(0.0f)
    , m_viewportY(0.0f)
    , m_viewportWidth(0.0f)
    , m_viewportHeight(0.0f)
    , m_viewportRenderX(0.0f)
    , m_viewportRenderY(0.0f)
    , m_renderedObjects(0)
    , m_activeCollisions(0)
    , m_estimatedResourceBytes(0)
    , m_resourceCount(0)
    , m_dx12BackendInitialized(false)
    , m_imguiSrvCpuStart{}
    , m_imguiSrvGpuStart{}
    , m_imguiSrvDescriptorSize(0)
    , m_initialized(false)
    , m_renderer(nullptr) {
    
    // Инициализируем snap значения
    m_snapValues[0] = 1.0f; // translate
    m_snapValues[1] = 15.0f; // rotate (degrees)
    m_snapValues[2] = 0.5f; // scale
}

EditorGUI::~EditorGUI() {
    if (m_initialized) {
        Shutdown();
    }
}

bool EditorGUI::Initialize(HWND hwnd, RenderAdapter* renderer) {
    LOG_INFO("Initializing EditorGUI with Dear ImGui...");
    
    m_renderer = renderer;
    
    // Initialize ImGui
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    
    // Включаем docking и viewport
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
    
    // Настраиваем стиль
    ImGui::StyleColorsDark();
    
    // Когда viewports включены, настраиваем стиль для окон
    ImGuiStyle& style = ImGui::GetStyle();
    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
        style.WindowRounding = 0.0f;
        style.Colors[ImGuiCol_WindowBg].w = 1.0f;
    }
    
    // Инициализируем платформенные бэкенды
    if (!ImGui_ImplWin32_Init(hwnd)) {
        LOG_ERROR("Failed to initialize ImGui Win32 backend");
        return false;
    }
    
    // Получаем DirectX 12 устройство от рендера
    auto* d3d12Adapter = dynamic_cast<D3D12Adapter*>(renderer);
    if (!d3d12Adapter) {
        LOG_ERROR("Renderer is not D3D12Adapter");
        ImGui_ImplWin32_Shutdown();
        return false;
    }
    
    // Инициализируем DirectX 12 backend (правильные параметры)
    ID3D12DescriptorHeap* imguiSrvHeap = d3d12Adapter->GetSRVHeap();
    m_imguiSrvCpuStart = imguiSrvHeap->GetCPUDescriptorHandleForHeapStart();
    m_imguiSrvGpuStart = imguiSrvHeap->GetGPUDescriptorHandleForHeapStart();
    m_imguiSrvDescriptorSize = d3d12Adapter->GetDevice()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    m_imguiSrvDescriptorUsed.assign(imguiSrvHeap->GetDesc().NumDescriptors, 0);

    ImGui_ImplDX12_InitInfo initInfo;
    initInfo.Device = d3d12Adapter->GetDevice();
    initInfo.CommandQueue = d3d12Adapter->GetCommandQueue();
    initInfo.NumFramesInFlight = D3D12Adapter::GetFrameCount();
    initInfo.RTVFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    initInfo.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    initInfo.SrvDescriptorHeap = imguiSrvHeap;
    initInfo.SrvDescriptorAllocFn = &EditorGUI::AllocateImGuiSrvDescriptor;
    initInfo.SrvDescriptorFreeFn = &EditorGUI::FreeImGuiSrvDescriptor;
    initInfo.UserData = this;

    if (!ImGui_ImplDX12_Init(&initInfo)) {
        LOG_ERROR("Failed to initialize ImGui DirectX 12 backend");
        ImGui_ImplWin32_Shutdown();
        return false;
    }
    m_dx12BackendInitialized = true;
    
    m_initialized = true;
    LOG_INFO("EditorGUI initialized successfully with Dear ImGui");
    return true;
}

void EditorGUI::Shutdown() {
    CancelBackgroundWork();
    if (m_jobs) {
        try { m_jobs->Wait(m_sceneLoad); } catch (...) {}
        try { m_jobs->Wait(m_sceneCleanup); } catch (...) {}
    }
    if (!m_initialized) return;
    
    LOG_INFO("Shutting down EditorGUI...");
    
    // Shutdown ImGui
    if (m_dx12BackendInitialized) {
        ImGui_ImplDX12_Shutdown();
        m_dx12BackendInitialized = false;
    }
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    m_imguiSrvDescriptorUsed.clear();
    
    m_initialized = false;
    LOG_INFO("EditorGUI shutdown complete");
}

void EditorGUI::AllocateImGuiSrvDescriptor(ImGui_ImplDX12_InitInfo* info,
                                           D3D12_CPU_DESCRIPTOR_HANDLE* outCpuHandle,
                                           D3D12_GPU_DESCRIPTOR_HANDLE* outGpuHandle) {
    if (!info || !info->UserData || !outCpuHandle || !outGpuHandle) {
        return;
    }

    auto* editor = static_cast<EditorGUI*>(info->UserData);
    for (size_t index = 0; index < editor->m_imguiSrvDescriptorUsed.size(); ++index) {
        if (editor->m_imguiSrvDescriptorUsed[index] != 0) {
            continue;
        }

        editor->m_imguiSrvDescriptorUsed[index] = 1;
        outCpuHandle->ptr = editor->m_imguiSrvCpuStart.ptr + index * editor->m_imguiSrvDescriptorSize;
        outGpuHandle->ptr = editor->m_imguiSrvGpuStart.ptr + index * editor->m_imguiSrvDescriptorSize;
        return;
    }

    LOG_ERROR("ImGui SRV descriptor heap exhausted");
    outCpuHandle->ptr = 0;
    outGpuHandle->ptr = 0;
}

void EditorGUI::FreeImGuiSrvDescriptor(ImGui_ImplDX12_InitInfo* info,
                                       D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
                                       D3D12_GPU_DESCRIPTOR_HANDLE) {
    if (!info || !info->UserData) {
        return;
    }

    auto* editor = static_cast<EditorGUI*>(info->UserData);
    if (editor->m_imguiSrvDescriptorSize == 0 || cpuHandle.ptr < editor->m_imguiSrvCpuStart.ptr) {
        return;
    }

    const size_t index = static_cast<size_t>((cpuHandle.ptr - editor->m_imguiSrvCpuStart.ptr) / editor->m_imguiSrvDescriptorSize);
    if (index < editor->m_imguiSrvDescriptorUsed.size()) {
        editor->m_imguiSrvDescriptorUsed[index] = 0;
    }
}

void EditorGUI::Update(World* world, float deltaTime) {
    if (!m_initialized || !world) return;
    PumpSceneLoad(world);
    
    // Обновляем статистику FPS
    m_frameTime = deltaTime * 1000.0f; // в миллисекундах
    m_frameCount++;
    m_fpsTimer += deltaTime;
    
    if (m_fpsTimer >= 1.0f) {
        m_fps = static_cast<float>(m_frameCount) / m_fpsTimer;
        m_frameCount = 0;
        m_fpsTimer = 0.0f;
    }

    m_resourceCount = static_cast<int>(ResourceCatalog::GetInstance().GetAssetCount());
    m_estimatedResourceBytes = static_cast<size_t>(ResourceCatalog::GetInstance().GetTotalSizeBytes());
    
    // Start ImGui frame
    if (m_dx12BackendInitialized) {
        ImGui_ImplDX12_NewFrame();
    }
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    
    // Инициализируем ImGuizmo для текущего кадра
    ImGuizmo::BeginFrame();
    
    // Создаем dockspace
    CreateDockSpace();
    
    // Создаем главное меню
    CreateMainMenuBar(world);
    
    // Создаем панель инструментов
    CreateToolbar();
    CreateLabPanel();
    
    // Создаем панели редактора
    if (m_showSceneHierarchy) {
        CreateSceneHierarchy(world);
    }
    
    if (m_showInspector) {
        CreateInspector(world);
    }
    
    if (m_showViewport) {
        CreateViewport(world);
    }
    
    if (m_showStatistics) {
        CreateStatistics(world, deltaTime);
    }
    
    if (m_showAssetBrowser) {
        CreateAssetBrowser();
    }
    
    if (m_showConsole) {
        CreateConsole();
    }
    
    // Показываем demo окно если нужно
    // Обрабатываем Gizmo
    HandleGizmo(world);
}

void EditorGUI::Render() {
    if (!m_initialized) return;
    
    // Render ImGui
    ImGui::Render();
    
    // Получаем command list от рендера для отрисовки ImGui
    auto* d3d12Adapter = dynamic_cast<D3D12Adapter*>(m_renderer);
    if (m_dx12BackendInitialized && d3d12Adapter && d3d12Adapter->GetCommandList()) {
        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), d3d12Adapter->GetCommandList());
    }
    
    // Update and Render additional Platform Windows
    ImGuiIO& io = ImGui::GetIO();
    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
        ImGui::UpdatePlatformWindows();
        ImGui::RenderPlatformWindowsDefault();
    }
}

bool EditorGUI::WantCaptureMouse() const {
    if (!m_initialized) return false;
    return ImGui::GetIO().WantCaptureMouse;
}

bool EditorGUI::WantCaptureKeyboard() const {
    if (!m_initialized) return false;
    return ImGui::GetIO().WantCaptureKeyboard;
}

void EditorGUI::CreateMainMenuBar(World* world) {
    if (ImGui::BeginMainMenuBar()) {
        if (ImGui::BeginMenu("File")) {
            if (ImGui::MenuItem("New Scene", "Ctrl+N")) {
                NewScene(world);
            }
            if (ImGui::MenuItem("Open Scene", "Ctrl+O")) {
                LoadScene(world, "saved_scene.json");
            }
            if (ImGui::MenuItem("Save Scene", "Ctrl+S")) {
                SaveScene(world, "saved_scene.json");
            }
            if (ImGui::MenuItem("Save Scene As", "Ctrl+Shift+S")) {
                SaveScene(world, "saved_scene_as.json");
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Import Asset")) {
                LOG_INFO("Import Asset requested");
            }
            if (ImGui::MenuItem("Export Scene")) {
                LOG_INFO("Export Scene requested");
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Exit", "Alt+F4")) {
                LOG_INFO("Exit requested");
            }
            ImGui::EndMenu();
        }
        
        if (ImGui::BeginMenu("Edit")) {
            if (ImGui::MenuItem("Undo", "Ctrl+Z")) {
                LOG_INFO("Undo requested");
            }
            if (ImGui::MenuItem("Redo", "Ctrl+Y")) {
                LOG_INFO("Redo requested");
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Cut", "Ctrl+X")) {
                LOG_INFO("Cut requested");
            }
            if (ImGui::MenuItem("Copy", "Ctrl+C")) {
                LOG_INFO("Copy requested");
            }
            if (ImGui::MenuItem("Paste", "Ctrl+V")) {
                LOG_INFO("Paste requested");
            }
            if (ImGui::MenuItem("Delete", "Del")) {
                if (m_hasSelectedEntity && world && world->IsEntityValid(m_selectedEntity)) {
                    world->DestroyEntity(m_selectedEntity);
                    m_hasSelectedEntity = false;
                    m_selectedEntity = 0;
                    LOG_INFO("Deleted selected entity");
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Select All", "Ctrl+A")) {
                LOG_INFO("Select All requested");
            }
            ImGui::EndMenu();
        }
        
        if (ImGui::BeginMenu("View")) {
            ImGui::MenuItem("Scene Hierarchy", nullptr, &m_showSceneHierarchy);
            ImGui::MenuItem("Inspector", nullptr, &m_showInspector);
            ImGui::MenuItem("Viewport", nullptr, &m_showViewport);
            ImGui::MenuItem("Statistics", nullptr, &m_showStatistics);
            ImGui::MenuItem("Asset Browser", nullptr, &m_showAssetBrowser);
            ImGui::MenuItem("Console", nullptr, &m_showConsole);
            ImGui::EndMenu();
        }
        
        if (ImGui::BeginMenu("GameObject")) {
            if (ImGui::MenuItem("Create Empty")) {
                CreatePrimitive(world, static_cast<int>(PrimitiveType::Triangle), "Empty Entity");
            }
            ImGui::Separator();
            if (ImGui::BeginMenu("3D Object")) {
                if (ImGui::MenuItem("Cube")) {
                    CreatePrimitive(world, static_cast<int>(PrimitiveType::Cube), "Cube");
                }
                if (ImGui::MenuItem("Sphere")) {
                    CreatePrimitive(world, static_cast<int>(PrimitiveType::Cube), "Sphere Proxy");
                }
                if (ImGui::MenuItem("Plane")) {
                    CreatePrimitive(world, static_cast<int>(PrimitiveType::Quad), "Plane");
                }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Light")) {
                if (ImGui::MenuItem("Directional Light")) {
                    LOG_INFO("Create Directional Light requested");
                }
                if (ImGui::MenuItem("Point Light")) {
                    LOG_INFO("Create Point Light requested");
                }
                ImGui::EndMenu();
            }
            ImGui::EndMenu();
        }
        
        if (ImGui::BeginMenu("Help")) {
            if (ImGui::MenuItem("Documentation")) {
                LOG_INFO("Documentation requested");
            }
            if (ImGui::MenuItem("Shortcuts")) {
                LOG_INFO("Shortcuts requested");
            }
            ImGui::Separator();
            if (ImGui::MenuItem("About AID5.1")) {
                LOG_INFO("About dialog requested");
            }
            ImGui::EndMenu();
        }
        
        ImGui::EndMainMenuBar();
    }
}

void EditorGUI::CreateDockSpace() {
    // Создаем dockspace поверх главного viewport
    static bool dockspaceOpen = true;
    static bool opt_fullscreen_persistant = true;
    bool opt_fullscreen = opt_fullscreen_persistant;
    static ImGuiDockNodeFlags dockspace_flags = ImGuiDockNodeFlags_PassthruCentralNode | ImGuiDockNodeFlags_NoDockingOverCentralNode;
    static bool dockLayoutBuilt = false;

    // Мы используем ImGuiWindowFlags_NoDocking чтобы сделать родительское окно не dockable
    ImGuiWindowFlags window_flags = ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoDocking;
    if (opt_fullscreen) {
        ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->Pos);
        ImGui::SetNextWindowSize(viewport->Size);
        ImGui::SetNextWindowViewport(viewport->ID);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        window_flags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove;
        window_flags |= ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;
    }

    // Когда используем ImGuiDockNodeFlags_PassthruCentralNode, DockSpace будет рендерить фон
    if (dockspace_flags & ImGuiDockNodeFlags_PassthruCentralNode)
        window_flags |= ImGuiWindowFlags_NoBackground;

    // Важно: обратите внимание, что мы продолжаем использовать ImGuiWindowFlags_NoMove даже когда opt_fullscreen == false.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.0f);
    ImGui::Begin("DockSpace Demo", &dockspaceOpen, window_flags);
    ImGui::PopStyleVar();

    if (opt_fullscreen)
        ImGui::PopStyleVar(2);

    // DockSpace
    ImGuiIO& io = ImGui::GetIO();
    if (io.ConfigFlags & ImGuiConfigFlags_DockingEnable) {
        ImGuiID dockspace_id = ImGui::GetID("MyDockSpace");
        ImGui::DockSpace(dockspace_id, ImVec2(0.0f, 0.0f), dockspace_flags);

        if (!dockLayoutBuilt) {
            dockLayoutBuilt = true;
            ImGuiViewport* viewport = ImGui::GetMainViewport();

            ImGui::DockBuilderRemoveNode(dockspace_id);
            ImGui::DockBuilderAddNode(dockspace_id, ImGuiDockNodeFlags_DockSpace | dockspace_flags);
            ImGui::DockBuilderSetNodePos(dockspace_id, viewport->Pos);
            ImGui::DockBuilderSetNodeSize(dockspace_id, viewport->Size);

            ImGuiID dockMain = dockspace_id;
            ImGuiID dockLeft = 0;
            ImGuiID dockRight = 0;
            ImGuiID dockBottom = 0;
            ImGuiID dockTop = 0;

            ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Left, 0.22f, &dockLeft, &dockMain);
            ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Right, 0.25f, &dockRight, &dockMain);
            ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Down, 0.24f, &dockBottom, &dockMain);
            ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Up, 0.12f, &dockTop, &dockMain);

            ImGui::DockBuilderDockWindow("Scene Hierarchy", dockLeft);
            ImGui::DockBuilderDockWindow("Inspector", dockRight);
            ImGui::DockBuilderDockWindow("Statistics", dockBottom);
            ImGui::DockBuilderDockWindow("Asset Browser", dockBottom);
            ImGui::DockBuilderDockWindow("Console", dockBottom);
            ImGui::DockBuilderDockWindow("Toolbar", dockTop);
            ImGui::DockBuilderFinish(dockspace_id);
        }

        if (ImGuiDockNode* centralNode = ImGui::DockBuilderGetCentralNode(dockspace_id)) {
            ImGuiViewport* mainViewport = ImGui::GetMainViewport();
            m_viewportX = centralNode->Pos.x;
            m_viewportY = centralNode->Pos.y;
            m_viewportWidth = centralNode->Size.x;
            m_viewportHeight = centralNode->Size.y;
            m_viewportRenderX = m_viewportX - mainViewport->Pos.x;
            m_viewportRenderY = m_viewportY - mainViewport->Pos.y;
        }
    }

    ImGui::End();
}

void EditorGUI::CreateSceneHierarchy(World* world) {
    if (ImGui::Begin("Scene Hierarchy", &m_showSceneHierarchy)) {
        // Получаем все сущности
        const auto& entities = world->GetAllEntities();
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(entities.size()));
        while (clipper.Step()) for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const uint32_t entity = entities[static_cast<size_t>(row)];
            auto* tag = world->GetComponent<Tag>(entity);
            std::string name = tag ? tag->name : ("Entity " + std::to_string(entity));
            
            bool isSelected = (m_hasSelectedEntity && m_selectedEntity == entity);
            
            if (ImGui::Selectable(name.c_str(), isSelected)) {
                m_selectedEntity = entity;
                m_hasSelectedEntity = true;
                LOG_INFO("Selected entity: " + name);
            }
        }
    }
    ImGui::End();
}

void EditorGUI::CreateInspector(World* world) {
    if (ImGui::Begin("Inspector", &m_showInspector)) {
        if (m_hasSelectedEntity && world->IsEntityValid(m_selectedEntity)) {
            ImGui::Text("Entity ID: %u", m_selectedEntity);
            ImGui::Separator();
            
            // Transform компонент
            if (auto* transform = world->GetComponent<Transform>(m_selectedEntity)) {
                if (ImGui::TreeNode("Transform")) {
                    float pos[3] = { transform->position.x, transform->position.y, transform->position.z };
                    if (ImGui::DragFloat3("Position", pos, 0.1f)) {
                        transform->position.x = pos[0];
                        transform->position.y = pos[1];
                        transform->position.z = pos[2];
                    }
                    
                    float rot[3] = {
                        DirectX::XMConvertToDegrees(transform->rotation.x),
                        DirectX::XMConvertToDegrees(transform->rotation.y),
                        DirectX::XMConvertToDegrees(transform->rotation.z)
                    };
                    if (ImGui::DragFloat3("Rotation", rot, 1.0f)) {
                        transform->rotation.x = DirectX::XMConvertToRadians(rot[0]);
                        transform->rotation.y = DirectX::XMConvertToRadians(rot[1]);
                        transform->rotation.z = DirectX::XMConvertToRadians(rot[2]);
                    }
                    
                    float scale[3] = { transform->scale.x, transform->scale.y, transform->scale.z };
                    if (ImGui::DragFloat3("Scale", scale, 0.1f)) {
                        transform->scale.x = scale[0];
                        transform->scale.y = scale[1];
                        transform->scale.z = scale[2];
                    }
                    
                    ImGui::TreePop();
                }
            }
            
            // Tag компонент
            if (auto* tag = world->GetComponent<Tag>(m_selectedEntity)) {
                if (ImGui::TreeNode("Tag")) {
                    char buffer[256];
                    strncpy_s(buffer, tag->name.c_str(), sizeof(buffer) - 1);
                    buffer[sizeof(buffer) - 1] = '\0';
                    
                    if (ImGui::InputText("Name", buffer, sizeof(buffer))) {
                        tag->name = buffer;
                    }
                    
                    ImGui::TreePop();
                }
            }
            
            // MeshRenderer компонент
            if (auto* meshRenderer = world->GetComponent<MeshRenderer>(m_selectedEntity)) {
                if (ImGui::TreeNode("Mesh Renderer")) {
                    float color[4] = { 
                        meshRenderer->color.x, 
                        meshRenderer->color.y, 
                        meshRenderer->color.z,
                        meshRenderer->color.w
                    };
                    if (ImGui::ColorEdit4("Color", color)) {
                        meshRenderer->color.x = color[0];
                        meshRenderer->color.y = color[1];
                        meshRenderer->color.z = color[2];
                        meshRenderer->color.w = color[3];
                    }
                    
                    ImGui::Checkbox("Visible", &meshRenderer->visible);
                    
                    // Primitive Type
                    const char* primitiveTypes[] = { "Triangle", "Quad", "Cube" };
                    int currentType = static_cast<int>(meshRenderer->primitiveType);
                    if (ImGui::Combo("Primitive Type", &currentType, primitiveTypes, 3)) {
                        meshRenderer->primitiveType = static_cast<PrimitiveType>(currentType);
                    }

                    auto drawAssetCombo = [](const char* label, AssetType type, std::string& selectedPath) {
                        auto assets = ResourceCatalog::GetInstance().GetAssetsByType(type);
                        std::string currentName = selectedPath.empty() ? "None" : selectedPath;
                        for (const AssetInfo* asset : assets) {
                            if (asset && asset->path == selectedPath) {
                                currentName = asset->name;
                                break;
                            }
                        }

                        if (ImGui::BeginCombo(label, currentName.c_str())) {
                            bool noneSelected = selectedPath.empty();
                            if (ImGui::Selectable("None", noneSelected)) {
                                selectedPath.clear();
                            }
                            if (noneSelected) {
                                ImGui::SetItemDefaultFocus();
                            }

                            for (const AssetInfo* asset : assets) {
                                if (!asset) {
                                    continue;
                                }
                                bool selected = (selectedPath == asset->path);
                                if (ImGui::Selectable(asset->name.c_str(), selected)) {
                                    selectedPath = asset->path;
                                }
                                if (ImGui::IsItemHovered()) {
                                    ImGui::SetTooltip("%s", asset->path.c_str());
                                }
                                if (selected) {
                                    ImGui::SetItemDefaultFocus();
                                }
                            }
                            ImGui::EndCombo();
                        }
                    };

                    drawAssetCombo("Mesh", AssetType::Mesh, meshRenderer->meshAssetPath);
                    drawAssetCombo("Texture", AssetType::Texture, meshRenderer->textureAssetPath);
                    ImGui::TextDisabled("Shader: built-in textured pipeline");
                    if (meshRenderer->meshResource) {
                        ImGui::Text("Mesh status: %s", ResourceStateName(meshRenderer->meshResource->state));
                        if (!meshRenderer->meshResource->error.empty()) ImGui::TextWrapped("%s", meshRenderer->meshResource->error.c_str());
                    }
                    if (meshRenderer->textureResource) {
                        ImGui::Text("Texture status: %s", ResourceStateName(meshRenderer->textureResource->state));
                        if (!meshRenderer->textureResource->error.empty()) ImGui::TextWrapped("%s", meshRenderer->textureResource->error.c_str());
                    }
                    
                    ImGui::TreePop();
                }
            }
            
            // Rigidbody компонент
            if (auto* rigidbody = world->GetComponent<Rigidbody>(m_selectedEntity)) {
                if (ImGui::TreeNode("Rigidbody")) {
                    ImGui::DragFloat("Mass", &rigidbody->mass, 0.1f, 0.1f, 100.0f);
                    ImGui::Checkbox("Use Gravity", &rigidbody->useGravity);
                    ImGui::Checkbox("Is Kinematic", &rigidbody->isKinematic);
                    
                    ImGui::Separator();
                    ImGui::Text("Physics Properties:");
                    ImGui::DragFloat("Drag", &rigidbody->drag, 0.01f, 0.0f, 1.0f);
                    ImGui::DragFloat("Restitution", &rigidbody->restitution, 0.01f, 0.0f, 1.0f);
                    
                    ImGui::Separator();
                    ImGui::Text("Runtime Info:");
                    // Показываем скорость только для чтения
                    ImGui::Text("Velocity: (%.2f, %.2f, %.2f)", 
                        rigidbody->velocity.x, rigidbody->velocity.y, rigidbody->velocity.z);
                    
                    ImGui::Checkbox("Is Sleeping", &rigidbody->isSleeping);
                    ImGui::Checkbox("Is Grounded", &rigidbody->isGrounded);
                    
                    if (ImGui::Button("Add Impulse Up")) {
                        rigidbody->AddImpulse({0.0f, 5.0f, 0.0f});
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Reset Velocity")) {
                        rigidbody->velocity = {0.0f, 0.0f, 0.0f};
                    }
                    
                    ImGui::TreePop();
                }
            }
            
            // Collider компонент
            if (auto* collider = world->GetComponent<Collider>(m_selectedEntity)) {
                if (ImGui::TreeNode("Collider")) {
                    ImGui::Checkbox("Is Trigger", &collider->isTrigger);
                    
                    // Тип коллайдера
                    const char* colliderTypes[] = { "Box", "Sphere" };
                    int currentType = static_cast<int>(collider->type);
                    if (ImGui::Combo("Collider Type", &currentType, colliderTypes, 2)) {
                        collider->type = static_cast<ColliderType>(currentType);
                    }
                    
                    if (collider->type == ColliderType::Box) {
                        float extents[3] = { collider->halfExtents.x, collider->halfExtents.y, collider->halfExtents.z };
                        if (ImGui::DragFloat3("Half Extents", extents, 0.1f)) {
                            collider->halfExtents.x = extents[0];
                            collider->halfExtents.y = extents[1];
                            collider->halfExtents.z = extents[2];
                        }
                    } else if (collider->type == ColliderType::Sphere) {
                        float radius = collider->halfExtents.x;
                        if (ImGui::DragFloat("Radius", &radius, 0.1f)) {
                            collider->halfExtents.x = radius;
                            collider->halfExtents.y = radius;
                            collider->halfExtents.z = radius;
                        }
                    }
                    
                    float offset[3] = { collider->offset.x, collider->offset.y, collider->offset.z };
                    if (ImGui::DragFloat3("Offset", offset, 0.1f)) {
                        collider->offset.x = offset[0];
                        collider->offset.y = offset[1];
                        collider->offset.z = offset[2];
                    }
                    
                    ImGui::TreePop();
                }
            }
        } else {
            ImGui::Text("No entity selected");
        }
    }
    ImGui::End();
}


void EditorGUI::CreateViewport(World* world) {
    if (!HasViewportRect()) {
        return;
    }

    ImVec2 viewportPos(m_viewportX, m_viewportY);
    ImVec2 viewportSize(m_viewportWidth, m_viewportHeight);
    ImVec2 viewportEnd(viewportPos.x + viewportSize.x, viewportPos.y + viewportSize.y);
    ImVec2 mousePos = ImGui::GetIO().MousePos;

    m_viewportHovered = mousePos.x >= viewportPos.x && mousePos.x <= viewportEnd.x &&
                        mousePos.y >= viewportPos.y && mousePos.y <= viewportEnd.y;
    m_viewportFocused = m_viewportHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left);

    ImDrawList* drawList = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
    const ImU32 borderColor = IM_COL32(90, 130, 190, m_viewportFocused ? 230 : 150);
    drawList->AddRect(viewportPos, viewportEnd, borderColor, 0.0f, 0, 1.0f);
    drawList->AddText(ImVec2(viewportPos.x + 10.0f, viewportPos.y + 8.0f), IM_COL32(220, 230, 240, 210), m_isPlayMode ? "PLAY" : "EDIT");

    if (m_hasSelectedEntity && world && world->IsEntityValid(m_selectedEntity)) {
        DrawGizmo(world, m_selectedEntity);
    }
}

void EditorGUI::CreateStatistics(World* world, float deltaTime) {
    if (ImGui::Begin("Statistics", &m_showStatistics)) {
        ImGui::Text("Performance");
        ImGui::Separator();
        ImGui::Text("FPS: %.1f", m_fps);
        ImGui::Text("Frame Time: %.2f ms", m_frameTime);
        
        ImGui::Text("");
        ImGui::Text("Scene");
        ImGui::Separator();
        
        auto entities = world->GetAllEntities();
        ImGui::Text("Total Entities: %zu", entities.size());
        
        // Подсчитываем объекты с MeshRenderer
        int renderableObjects = 0;
        for (uint32_t entity : entities) {
            if (world->GetComponent<MeshRenderer>(entity)) {
                renderableObjects++;
            }
        }
        ImGui::Text("Renderable Objects: %d", renderableObjects);
        ImGui::Text("Rendered Last Frame: %d", m_renderedObjects);
        
        // Подсчитываем физические объекты
        int physicsObjects = 0;
        for (uint32_t entity : entities) {
            if (world->GetComponent<Rigidbody>(entity)) {
                physicsObjects++;
            }
        }
        ImGui::Text("Physics Objects: %d", physicsObjects);
        ImGui::Text("Active Collisions: %d", m_activeCollisions);
        ImGui::Text("Resources: %d", m_resourceCount);
        ImGui::Text("Estimated Resource Memory: %.2f MB", static_cast<double>(m_estimatedResourceBytes) / (1024.0 * 1024.0));
    }
    ImGui::End();
}


void EditorGUI::CreateAssetBrowser() {
    if (ImGui::Begin("Asset Browser", &m_showAssetBrowser)) {
        auto& catalog = ResourceCatalog::GetInstance();
        ImGui::Text("Indexed Assets: %zu", catalog.GetAssetCount());
        if (catalog.IsRefreshing()) ImGui::TextDisabled("Scanning in background...");
        ImGui::SameLine();
        if (ImGui::Button("Refresh")) {
            catalog.Refresh();
        }
        ImGui::Separator();

        auto drawAssetGroup = [](const char* title, AssetType type) {
            auto assets = ResourceCatalog::GetInstance().GetAssetsByType(type);
            std::string nodeTitle = std::string(title) + " (" + std::to_string(assets.size()) + ")";
            if (ImGui::TreeNode(nodeTitle.c_str())) {
                for (const AssetInfo* asset : assets) {
                    if (!asset) {
                        continue;
                    }
                    ImGui::Selectable(asset->name.c_str());
                    ImGui::SameLine();
                    ImGui::TextDisabled("%.2f KB", static_cast<double>(asset->sizeBytes) / 1024.0);
                    if (ImGui::IsItemHovered() || ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        ImGui::SetTooltip("%s", asset->path.c_str());
                    }
                }
                ImGui::TreePop();
            }
        };

        drawAssetGroup("Meshes", AssetType::Mesh);
        drawAssetGroup("Textures", AssetType::Texture);
        drawAssetGroup("Shaders", AssetType::Shader);
        drawAssetGroup("Materials", AssetType::Material);
    }
    ImGui::End();
}


void EditorGUI::CreateConsole() {
    if (ImGui::Begin("Console", &m_showConsole)) {
        static bool showInfo = true;
        static bool showWarning = true;
        static bool showError = true;
        static bool showDebug = true;

        ImGui::Checkbox("Info", &showInfo);
        ImGui::SameLine();
        ImGui::Checkbox("Warning", &showWarning);
        ImGui::SameLine();
        ImGui::Checkbox("Error", &showError);
        ImGui::SameLine();
        ImGui::Checkbox("Debug", &showDebug);
        ImGui::SameLine();
        if (ImGui::Button("Clear")) {
            Logger::GetInstance().ClearEntries();
        }

        ImGui::Separator();
        ImGui::BeginChild("ScrollingRegion", ImVec2(0, -ImGui::GetFrameHeightWithSpacing()), false, ImGuiWindowFlags_HorizontalScrollbar);

        const auto entries = Logger::GetInstance().GetRecentEntries();
        for (const auto& entry : entries) {
            bool visible = false;
            ImVec4 color(0.82f, 0.84f, 0.88f, 1.0f);
            switch (entry.level) {
                case LogLevel::INFO:
                    visible = showInfo;
                    color = ImVec4(0.72f, 0.95f, 0.72f, 1.0f);
                    break;
                case LogLevel::WARNING:
                    visible = showWarning;
                    color = ImVec4(1.0f, 0.88f, 0.45f, 1.0f);
                    break;
                case LogLevel::ERROR_LOG:
                    visible = showError;
                    color = ImVec4(1.0f, 0.45f, 0.45f, 1.0f);
                    break;
                case LogLevel::DEBUG:
                    visible = showDebug;
                    color = ImVec4(0.55f, 0.8f, 1.0f, 1.0f);
                    break;
            }

            if (visible) {
                ImGui::TextColored(color, "%s", entry.message.c_str());
            }
        }

        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) {
            ImGui::SetScrollHereY(1.0f);
        }
        ImGui::EndChild();

        static char inputBuffer[256] = "";
        if (ImGui::InputText("Command", inputBuffer, sizeof(inputBuffer), ImGuiInputTextFlags_EnterReturnsTrue)) {
            LOG_INFO("Console command: " + std::string(inputBuffer));
            inputBuffer[0] = '\0';
        }
    }
    ImGui::End();
}

void EditorGUI::CreateToolbar() {
    if (ImGui::Begin("Toolbar", nullptr, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        // Кнопки Play/Stop
        if (m_isPlayMode) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.8f, 0.2f, 0.2f, 1.0f));
            if (ImGui::Button("■ Stop")) {
                m_isPlayMode = false;
                LOG_INFO("Switched to Edit mode");
            }
            ImGui::PopStyleColor();
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.2f, 0.8f, 0.2f, 1.0f));
            if (ImGui::Button("▶ Play")) {
                m_isPlayMode = true;
                LOG_INFO("Switched to Play mode");
            }
            ImGui::PopStyleColor();
        }
        
        ImGui::SameLine();
        ImGui::Text("Mode: %s", m_isPlayMode ? "Play" : "Edit");
        
        ImGui::Separator();
        
        // Gizmo операции
        ImGui::Text("Gizmo:");
        ImGui::SameLine();
        
        if (ImGui::RadioButton("Translate", m_gizmoOperation == GizmoOperation::Translate)) {
            m_gizmoOperation = GizmoOperation::Translate;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("Rotate", m_gizmoOperation == GizmoOperation::Rotate)) {
            m_gizmoOperation = GizmoOperation::Rotate;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("Scale", m_gizmoOperation == GizmoOperation::Scale)) {
            m_gizmoOperation = GizmoOperation::Scale;
        }
        
        ImGui::SameLine();
        ImGui::Separator();
        ImGui::SameLine();
        
        // Gizmo режим
        if (ImGui::RadioButton("World", m_gizmoMode == GizmoMode::World)) {
            m_gizmoMode = GizmoMode::World;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("Local", m_gizmoMode == GizmoMode::Local)) {
            m_gizmoMode = GizmoMode::Local;
        }
        
        ImGui::SameLine();
        ImGui::Separator();
        ImGui::SameLine();
        
        // Snap настройки
        ImGui::Checkbox("Snap", &m_useSnap);
        if (m_useSnap) {
            ImGui::SameLine();
            switch (m_gizmoOperation) {
                case GizmoOperation::Translate:
                    ImGui::DragFloat("##snap", &m_snapValues[0], 0.1f, 0.1f, 10.0f, "%.1f");
                    break;
                case GizmoOperation::Rotate:
                    ImGui::DragFloat("##snap", &m_snapValues[1], 1.0f, 1.0f, 90.0f, "%.0f°");
                    break;
                case GizmoOperation::Scale:
                    ImGui::DragFloat("##snap", &m_snapValues[2], 0.05f, 0.05f, 2.0f, "%.2f");
                    break;
            }
        }
    }
    ImGui::End();
}

void EditorGUI::HandleGizmo(World* world) {
    // Обрабатываем горячие клавиши для Gizmo
    if (ImGui::IsKeyPressed(ImGuiKey_Q)) {
        m_gizmoOperation = GizmoOperation::Translate;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_W)) {
        m_gizmoOperation = GizmoOperation::Rotate;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_E)) {
        m_gizmoOperation = GizmoOperation::Scale;
    }
    
    // Переключение между World/Local режимами
    if (ImGui::IsKeyPressed(ImGuiKey_R)) {
        m_gizmoMode = (m_gizmoMode == GizmoMode::World) ? GizmoMode::Local : GizmoMode::World;
    }
}


void EditorGUI::DrawGizmo(World* world, uint32_t entity) {
    if (!world || !m_hasSelectedEntity || !world->IsEntityValid(entity) || !HasViewportRect()) {
        return;
    }

    auto* transform = world->GetComponent<Transform>(entity);
    if (!transform) {
        return;
    }

    auto cameraEntities = world->GetEntitiesWith<Transform, Camera>();
    Transform* cameraTransform = nullptr;
    Camera* camera = nullptr;
    for (Entity cameraEntity : cameraEntities) {
        auto* candidateCamera = world->GetComponent<Camera>(cameraEntity);
        if (candidateCamera && candidateCamera->isActive) {
            camera = candidateCamera;
            cameraTransform = world->GetComponent<Transform>(cameraEntity);
            break;
        }
    }

    if (!camera || !cameraTransform) {
        return;
    }

    using namespace DirectX;
    XMVECTOR eye = XMLoadFloat3(&cameraTransform->position);
    XMVECTOR at = XMVectorAdd(eye, camera->GetForward());
    XMMATRIX viewMatrix = XMMatrixLookAtLH(eye, at, camera->GetUp());
    XMMATRIX projectionMatrix = XMMatrixPerspectiveFovLH(camera->fov, GetViewportAspectRatio(), camera->nearPlane, camera->farPlane);
    XMMATRIX objectMatrix = transform->GetMatrix();

    XMFLOAT4X4 view;
    XMFLOAT4X4 projection;
    XMFLOAT4X4 object;
    XMStoreFloat4x4(&view, viewMatrix);
    XMStoreFloat4x4(&projection, projectionMatrix);
    XMStoreFloat4x4(&object, objectMatrix);

    ImGuizmo::SetOrthographic(false);
    ImGuizmo::SetDrawlist(ImGui::GetForegroundDrawList(ImGui::GetMainViewport()));
    ImGuizmo::SetRect(m_viewportX, m_viewportY, m_viewportWidth, m_viewportHeight);

    ImGuizmo::OPERATION operation = ImGuizmo::TRANSLATE;
    switch (m_gizmoOperation) {
        case GizmoOperation::Translate: operation = ImGuizmo::TRANSLATE; break;
        case GizmoOperation::Rotate: operation = ImGuizmo::ROTATE; break;
        case GizmoOperation::Scale: operation = ImGuizmo::SCALE; break;
    }

    ImGuizmo::MODE mode = (m_gizmoMode == GizmoMode::World) ? ImGuizmo::WORLD : ImGuizmo::LOCAL;
    float snap[3] = { m_snapValues[0], m_snapValues[0], m_snapValues[0] };
    if (m_gizmoOperation == GizmoOperation::Rotate) {
        snap[0] = snap[1] = snap[2] = m_snapValues[1];
    } else if (m_gizmoOperation == GizmoOperation::Scale) {
        snap[0] = snap[1] = snap[2] = m_snapValues[2];
    }

    if (ImGuizmo::Manipulate(
            reinterpret_cast<float*>(&view),
            reinterpret_cast<float*>(&projection),
            operation,
            mode,
            reinterpret_cast<float*>(&object),
            nullptr,
            m_useSnap ? snap : nullptr)) {
        float translation[3];
        float rotationDegrees[3];
        float scale[3];
        ImGuizmo::DecomposeMatrixToComponents(reinterpret_cast<float*>(&object), translation, rotationDegrees, scale);

        transform->position = XMFLOAT3(translation[0], translation[1], translation[2]);
        transform->rotation = XMFLOAT3(
            XMConvertToRadians(rotationDegrees[0]),
            XMConvertToRadians(rotationDegrees[1]),
            XMConvertToRadians(rotationDegrees[2]));
        transform->scale = XMFLOAT3(scale[0], scale[1], scale[2]);
    }
}

void EditorGUI::SetRuntimeStats(int renderedObjects, int activeCollisions) {
    m_renderedObjects = renderedObjects;
    m_activeCollisions = activeCollisions;
}

void EditorGUI::CreatePrimitive(World* world, int primitiveType, const char* name) {
    if (!world) {
        return;
    }

    Entity entity = world->CreateEntity();

    Transform transform;
    transform.position = DirectX::XMFLOAT3(0.0f, 1.0f, 0.0f);
    transform.scale = DirectX::XMFLOAT3(1.0f, 1.0f, 1.0f);
    world->AddComponent<Transform>(entity, transform);

    MeshRenderer mesh;
    mesh.primitiveType = static_cast<PrimitiveType>(primitiveType);
    mesh.color = DirectX::XMFLOAT4(0.35f, 0.72f, 0.95f, 1.0f);
    world->AddComponent<MeshRenderer>(entity, mesh);

    Tag tag;
    tag.name = name ? name : "Entity";
    world->AddComponent<Tag>(entity, tag);

    Collider collider;
    collider.type = ColliderType::Box;
    collider.halfExtents = DirectX::XMFLOAT3(0.5f, 0.5f, 0.5f);
    world->AddComponent<Collider>(entity, collider);

    m_selectedEntity = entity;
    m_hasSelectedEntity = true;
    LOG_INFO("Created entity: " + tag.name);
}

static void WriteVec3(std::ostream& out, const DirectX::XMFLOAT3& value) {
    out << "[" << value.x << "," << value.y << "," << value.z << "]";
}

static void WriteVec4(std::ostream& out, const DirectX::XMFLOAT4& value) {
    out << "[" << value.x << "," << value.y << "," << value.z << "," << value.w << "]";
}

static std::string EscapeJsonString(const std::string& value) {
    std::string result;
    result.reserve(value.size());
    for (char ch : value) {
        if (ch == '\\' || ch == '"') {
            result.push_back('\\');
        }
        result.push_back(ch);
    }
    return result;
}

void EditorGUI::SaveScene(World* world, const char* path) {
    if (!world || !path) {
        return;
    }

    std::ofstream file(path);
    if (!file) {
        LOG_ERROR(std::string("Failed to save scene: ") + path);
        return;
    }

    file << "{\n  \"scene\": \"AID5.1 Editor Scene\",\n  \"entities\": [\n";
    const auto& entities = world->GetAllEntities();
    bool firstEntity = true;
    for (Entity entity : entities) {
        if (!firstEntity) {
            file << ",\n";
        }
        firstEntity = false;

        file << "    {\n";
        file << "      \"id\": " << entity;

        if (auto* tag = world->GetComponent<Tag>(entity)) {
            file << ",\n      \"tag\": \"" << EscapeJsonString(tag->name) << "\"";
        }
        if (auto* transform = world->GetComponent<Transform>(entity)) {
            file << ",\n      \"transform\": { \"position\": ";
            WriteVec3(file, transform->position);
            file << ", \"rotation\": ";
            WriteVec3(file, transform->rotation);
            file << ", \"scale\": ";
            WriteVec3(file, transform->scale);
            file << " }";
        }
        if (auto* mesh = world->GetComponent<MeshRenderer>(entity)) {
            file << ",\n      \"meshRenderer\": { \"primitiveType\": " << static_cast<int>(mesh->primitiveType)
                 << ", \"visible\": " << (mesh->visible ? "true" : "false")
                 << ", \"meshAssetPath\": \"" << EscapeJsonString(mesh->meshAssetPath) << "\""
                 << ", \"textureAssetPath\": \"" << EscapeJsonString(mesh->textureAssetPath) << "\""
                 << ", \"shaderAssetPath\": \"" << EscapeJsonString(mesh->shaderAssetPath) << "\""
                 << ", \"color\": ";
            WriteVec4(file, mesh->color);
            file << " }";
        }
        if (auto* rigidbody = world->GetComponent<Rigidbody>(entity)) {
            file << ",\n      \"rigidbody\": { \"mass\": " << rigidbody->mass
                 << ", \"useGravity\": " << (rigidbody->useGravity ? "true" : "false")
                 << ", \"isKinematic\": " << (rigidbody->isKinematic ? "true" : "false")
                 << ", \"velocity\": ";
            WriteVec3(file, rigidbody->velocity);
            file << " }";
        }
        if (auto* collider = world->GetComponent<Collider>(entity)) {
            file << ",\n      \"collider\": { \"type\": " << static_cast<int>(collider->type)
                 << ", \"isTrigger\": " << (collider->isTrigger ? "true" : "false")
                 << ", \"halfExtents\": ";
            WriteVec3(file, collider->halfExtents);
            file << ", \"offset\": ";
            WriteVec3(file, collider->offset);
            file << " }";
        }
        if (auto* camera = world->GetComponent<Camera>(entity)) {
            file << ",\n      \"camera\": { \"fov\": " << camera->fov
                 << ", \"nearPlane\": " << camera->nearPlane
                 << ", \"farPlane\": " << camera->farPlane
                 << ", \"aspectRatio\": " << camera->aspectRatio
                 << ", \"yaw\": " << camera->yaw
                 << ", \"pitch\": " << camera->pitch
                 << ", \"isActive\": " << (camera->isActive ? "true" : "false")
                 << " }";
        }
        if (auto* hierarchy = world->GetComponent<Hierarchy>(entity)) {
            file << ",\n      \"hierarchy\": { \"parent\": " << hierarchy->parent << " }";
        }

        file << "\n    }";
    }
    file << "\n  ]\n}\n";
    LOG_INFO(std::string("Scene saved to ") + path);
}

void EditorGUI::NewScene(World* world) {
    if (!world) {
        return;
    }

    CancelBackgroundWork();
    auto old = std::make_unique<World>(); world->SwapScene(*old); RetireScene(std::move(old));
    m_hasSelectedEntity = false;
    m_selectedEntity = 0;

    Entity cameraEntity = world->CreateEntity();
    Transform cameraTransform;
    cameraTransform.position = DirectX::XMFLOAT3(0.0f, 5.0f, 10.0f);
    cameraTransform.rotation = DirectX::XMFLOAT3(DirectX::XMConvertToRadians(-20.0f), 0.0f, 0.0f);
    world->AddComponent<Transform>(cameraEntity, cameraTransform);

    Camera camera;
    camera.fov = DirectX::XM_PIDIV4;
    camera.farPlane = 1000.0f;
    camera.yaw = -DirectX::XM_PIDIV2;
    camera.pitch = DirectX::XMConvertToRadians(-20.0f);
    camera.isActive = true;
    world->AddComponent<Camera>(cameraEntity, camera);

    Tag cameraTag;
    cameraTag.name = "Editor Camera";
    world->AddComponent<Tag>(cameraEntity, cameraTag);

    Entity groundEntity = world->CreateEntity();
    Transform groundTransform;
    groundTransform.position = DirectX::XMFLOAT3(0.0f, -1.0f, 0.0f);
    groundTransform.scale = DirectX::XMFLOAT3(20.0f, 1.0f, 20.0f);
    world->AddComponent<Transform>(groundEntity, groundTransform);

    MeshRenderer groundMesh;
    groundMesh.primitiveType = PrimitiveType::Cube;
    groundMesh.color = DirectX::XMFLOAT4(0.45f, 0.5f, 0.55f, 1.0f);
    world->AddComponent<MeshRenderer>(groundEntity, groundMesh);

    Collider groundCollider = Collider::CreateBox(10.0f, 0.5f, 10.0f);
    world->AddComponent<Collider>(groundEntity, groundCollider);

    Tag groundTag;
    groundTag.name = "Ground";
    world->AddComponent<Tag>(groundEntity, groundTag);

    LOG_INFO("New scene created");
}

void EditorGUI::LoadScene(World* world, const char* path) {
    if (!world || !path || !m_jobs) return;
    if (!m_sceneLoad.IsComplete() || m_buildWorld) {
        LOG_WARNING("A scene is already loading"); return;
    }
    m_sceneLoad = JobGroup{};
    m_sceneMailbox = std::make_shared<SceneMailbox>();
    const auto mailbox = m_sceneMailbox;
    const std::string filename(path);
    auto task = [mailbox, filename] {
        try {
            auto document = std::make_unique<SceneDocument>(LoadSceneDocument(filename, [mailbox] { return mailbox->cancelled.load(); }));
            std::lock_guard<std::mutex> lock(mailbox->mutex);
            if (!mailbox->cancelled.load()) mailbox->document = std::move(document);
        } catch (const std::exception& e) {
            std::lock_guard<std::mutex> lock(mailbox->mutex); mailbox->error = e.what();
        }
    };
    if (m_resources && m_resources->IsSynchronous()) task();
    else if (!m_jobs->Submit(m_sceneLoad, task, JobLane::Streaming, JobPriority::High)) LOG_WARNING("Scene job rejected during shutdown");
}

void EditorGUI::SetLabServices(JobSystem* jobs, ResourceManager* resources, RenderSystem* renderSystem, bool interactive) {
    m_jobs = jobs; m_resources = resources; m_renderSystem = renderSystem; m_labInteractive = interactive;
}

void EditorGUI::CancelBackgroundWork() {
    if (m_sceneMailbox) m_sceneMailbox->cancelled.store(true);
    m_sceneDocument.reset(); m_buildWorld.reset(); m_sceneIds.clear();
    m_sceneCursor = m_hierarchyCursor = 0;
}

void EditorGUI::RetireScene(std::unique_ptr<World> world) {
    if (!world) return;
    if (m_jobs) {
        // The old world has no systems and is no longer observed by the editor.
        // GPU assets used by submitted frames remain retained by the renderer.
        std::shared_ptr<World> retired(std::move(world));
        m_jobs->Submit(m_sceneCleanup, [retired] { (void)retired; }, JobLane::Streaming, JobPriority::Low);
    }
}

void EditorGUI::PumpSceneLoad(World* world) {
    ZoneScopedN("Scene.MainThreadPump");
    if (!m_sceneDocument && m_sceneMailbox && !m_sceneMailbox->cancelled.load()) {
        std::lock_guard<std::mutex> lock(m_sceneMailbox->mutex);
        if (!m_sceneMailbox->error.empty()) {
            LOG_ERROR(m_sceneMailbox->error); m_sceneMailbox->error.clear(); m_sceneMailbox->cancelled.store(true);
        } else if (m_sceneMailbox->document) {
            m_sceneDocument = std::move(m_sceneMailbox->document);
            m_buildWorld = std::make_unique<World>(); m_sceneIds.clear();
            m_sceneIds.reserve(m_sceneDocument->entities.size()); m_sceneCursor = m_hierarchyCursor = 0;
        }
    }
    if (!m_sceneDocument || !m_buildWorld) return;
    const auto& entities = m_sceneDocument->entities;
    constexpr size_t Budget = 128;
    size_t processed = 0;
    while (m_sceneCursor < entities.size() && processed++ < Budget) {
        const auto& source = entities[m_sceneCursor++];
        const Entity entity = m_buildWorld->CreateEntity(); m_sceneIds.emplace(source.id, entity);
        m_buildWorld->AddComponent(entity, Tag(source.tag));
        if (source.transform) {
            const auto& t = *source.transform;
            m_buildWorld->AddComponent(entity, Transform(DirectX::XMFLOAT3(t.position.data()), DirectX::XMFLOAT3(t.rotation.data()), DirectX::XMFLOAT3(t.scale.data())));
        }
        if (source.mesh) {
            const auto& m = *source.mesh; MeshRenderer mesh(static_cast<PrimitiveType>(m.primitive), DirectX::XMFLOAT4(m.color.data()));
            mesh.visible = m.visible; mesh.meshAssetPath = m.mesh; mesh.textureAssetPath = m.texture; mesh.shaderAssetPath = m.shader;
            m_buildWorld->AddComponent(entity, mesh);
        }
        if (source.rigidbody) {
            const auto& r = *source.rigidbody; Rigidbody rb; rb.mass = r.mass; rb.useGravity = r.gravity; rb.isKinematic = r.kinematic; rb.velocity = DirectX::XMFLOAT3(r.velocity.data());
            m_buildWorld->AddComponent(entity, rb);
        }
        if (source.collider) {
            const auto& c = *source.collider; Collider collider; collider.type = static_cast<ColliderType>(c.type); collider.isTrigger = c.trigger;
            collider.halfExtents = DirectX::XMFLOAT3(c.halfExtents.data()); collider.offset = DirectX::XMFLOAT3(c.offset.data()); m_buildWorld->AddComponent(entity, collider);
        }
        if (source.camera) {
            const auto& c = *source.camera; Camera camera; camera.fov = c.fov; camera.nearPlane = c.nearPlane; camera.farPlane = c.farPlane;
            camera.aspectRatio = c.aspect; camera.yaw = c.yaw; camera.pitch = c.pitch; camera.isActive = c.active; m_buildWorld->AddComponent(entity, camera);
        }
    }
    if (m_sceneCursor < entities.size()) return;
    processed = 0;
    while (m_hierarchyCursor < entities.size() && processed++ < Budget) {
        const auto& source = entities[m_hierarchyCursor++];
        if (!source.parent) continue;
        const auto entity = m_sceneIds.at(source.id), parent = m_sceneIds.at(source.parent);
        auto* hierarchy = m_buildWorld->GetComponent<Hierarchy>(entity);
        if (!hierarchy) hierarchy = m_buildWorld->AddComponent(entity, Hierarchy(parent));
        else hierarchy->parent = parent;
        auto* parentHierarchy = m_buildWorld->GetComponent<Hierarchy>(parent);
        if (!parentHierarchy) parentHierarchy = m_buildWorld->AddComponent(parent, Hierarchy{});
        parentHierarchy->AddChild(entity);
    }
    if (m_hierarchyCursor < entities.size()) return;
    if (!m_sceneDocument->hasCamera) {
        const Entity camera = m_buildWorld->CreateEntity(); Transform transform; transform.position = {0,5,-10};
        Camera component; component.yaw = DirectX::XM_PIDIV2;
        m_buildWorld->AddComponent(camera, transform); m_buildWorld->AddComponent(camera, component); m_buildWorld->AddComponent(camera, Tag("Editor Camera"));
    }
    world->SwapScene(*m_buildWorld); ClearSelection();
    RetireScene(std::move(m_buildWorld)); m_sceneDocument.reset(); m_sceneIds.clear();
    LOG_INFO("Scene finalized on main thread");
}

void EditorGUI::CreateLabPanel() {
    if (!m_jobs || !m_resources || !m_renderSystem) return;
    if (ImGui::Begin("Lab 1 - Job System")) {
        const auto jobs = m_jobs->GetStats(); const auto resources = m_resources->GetStats();
        ImGui::Text("Workers: %zu compute / %zu streaming", jobs.computeWorkers, jobs.streamingWorkers);
        ImGui::Text("Jobs: %zu queued, %zu running, %zu completed", jobs.queued, jobs.active, jobs.completed);
        ImGui::Text("Resources: %zu ready, %zu pending, %zu failed", resources.ready, resources.queued + resources.loading + resources.cpuReady + resources.uploading, resources.failed);
        ImGui::Text("Pump: %.3f ms (%zu uploads/frame)", resources.pumpMs, resources.uploadedThisFrame);
        ImGui::Text("Prepare: %.3f ms | Snapshot: %.3f | Submit: %.3f", m_renderSystem->GetPrepareMs(), m_renderSystem->GetSnapshotMs(), m_renderSystem->GetSubmitMs());
        if (!m_sceneLoad.IsComplete() || m_buildWorld) ImGui::Text("Scene loading... %zu entities finalized", m_sceneCursor);
        bool parallel = m_renderSystem->IsParallel();
        bool synchronous = m_resources->IsSynchronous();
        ImGui::BeginDisabled(!m_labInteractive);
        if (ImGui::Checkbox("Parallel render preparation", &parallel)) m_renderSystem->SetParallel(parallel);
        ImGui::BeginDisabled(!m_resources->IsIdle());
        if (ImGui::Checkbox("Synchronous loading (baseline)", &synchronous)) m_resources->SetSynchronous(synchronous);
        ImGui::EndDisabled();
        if (ImGui::Button("Create 12000-object scene") && m_createScene) { CancelBackgroundWork(); m_createScene(12000); }
        if (ImGui::Button("Load model/texture batch") && m_loadDemo) m_loadDemo();
        ImGui::EndDisabled();
        ImGui::TextWrapped("Pink cubes are placeholders. GPU resources appear after their upload fence. Resource status and errors are shown in the Inspector.");
    }
    ImGui::End();
}
