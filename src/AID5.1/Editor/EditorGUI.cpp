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
#include "../Resources/CreateSceneEntity.h"
#include "../Scripting/ScriptSystem.h"
#include "../Rendering/MaterialJson.h"
#include "../Utils/Logger.h"
#include "../Rendering/D3D12Adapter.h"

// Dear ImGui
#include <imgui.h>
#include <imgui_stdlib.h>
#include <imgui_internal.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx12.h>

// ImGuizmo для 3D манипуляторов
#include <ImGuizmo.h>

// DirectX 12
#include <d3d12.h>
#include <dxgi1_4.h>
#include <shellapi.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string_view>

namespace {
const ImVec4 Amber(0.98f, 0.68f, 0.30f, 1.0f);
const ImVec4 Muted(0.55f, 0.63f, 0.70f, 1.0f);
constexpr char ScriptAssetPayload[] = "AID_SCRIPT_ASSET";
constexpr char MaterialAssetPayload[] = "AID_MATERIAL_ASSET";
constexpr char TextureAssetPayload[] = "AID_TEXTURE_ASSET";
constexpr char MeshAssetPayload[] = "AID_MESH_ASSET";
constexpr char AudioAssetPayload[] = "AID_AUDIO_ASSET";

struct AssetStyle {
    const char* filter;
    const char* label;
    ImU32 color;
};

constexpr AssetStyle assetStyles[] = {
    {"Meshes",    "MESH",     IM_COL32(248, 179, 89, 255)},
    {"Textures",  "TEXTURE",  IM_COL32(83, 218, 183, 255)},
    {"Shaders",   "SHADER",   IM_COL32(195, 154, 255, 255)},
    {"Materials", "MATERIAL", IM_COL32(105, 185, 255, 255)},
    {"Audio",     "AUDIO",    IM_COL32(255, 139, 165, 255)},
    {"All",       "",         0}
};
static_assert(IM_ARRAYSIZE(assetStyles) == static_cast<int>(AssetType::Other) + 1);

bool OpenInTextEditor(HWND owner, const std::filesystem::path& source) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(source, error)) return false;

    const std::wstring arguments = L"\"" + source.wstring() + L"\"";
    const auto launch = [&](const std::filesystem::path& executable) {
        if (!executable.is_absolute() || !std::filesystem::is_regular_file(executable, error)) return false;
        const auto opened = ShellExecuteW(owner, L"open", executable.c_str(), arguments.c_str(), nullptr, SW_SHOWNORMAL);
        return reinterpret_cast<INT_PTR>(opened) > 32;
    };

    std::wstring expandedPath(32768, L'\0');
    const DWORD pathSize = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    std::wstring searchPath(pathSize, L'\0');
    if (const auto length = GetEnvironmentVariableW(L"PATH", searchPath.data(), pathSize); length && length < pathSize) {
        const auto found = SearchPathW(searchPath.c_str(), L"code.cmd", nullptr,
            static_cast<DWORD>(expandedPath.size()), expandedPath.data(), nullptr);
        if (found && found < expandedPath.size()) {
            const std::filesystem::path command(expandedPath.c_str());
            if (launch(command.parent_path().parent_path() / L"Code.exe")) return true;
        }
    }

    for (const auto* editor : {L"%LOCALAPPDATA%\\Programs\\Microsoft VS Code\\Code.exe",
             L"%ProgramFiles%\\Microsoft VS Code\\Code.exe", L"%SystemRoot%\\System32\\notepad.exe"}) {
        const auto count = ExpandEnvironmentStringsW(editor, expandedPath.data(), static_cast<DWORD>(expandedPath.size()));
        if (count && count <= expandedPath.size() && launch(expandedPath.c_str())) return true;
    }
    return false;
}

bool DrawAssetCard(const AssetInfo& asset, bool selected) {
    const auto& style = assetStyles[static_cast<size_t>(asset.type)];
    const auto position = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const bool clicked = ImGui::InvisibleButton("##Asset", ImVec2(width, 70));
    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 end(position.x + width, position.y + 70);
    draw->AddRectFilled(position, end,
        ImGui::IsItemHovered() ? IM_COL32(35, 46, 60, 255) : IM_COL32(25, 34, 46, 255), 5.0f);
    draw->AddRect(position, end, selected ? IM_COL32(226, 154, 66, 255) : IM_COL32(47, 60, 75, 255), 5.0f);
    draw->PushClipRect(position, ImVec2(end.x - 5, end.y), true);
    draw->AddText(ImVec2(position.x + 9, position.y + 9), style.color, style.label);
    draw->AddText(ImVec2(position.x + 9, position.y + 38), IM_COL32(224, 232, 240, 255), asset.name.c_str());
    draw->PopClipRect();
    return clicked;
}

bool OpenOutlinerFolder(const char* name, size_t count, bool defaultOpen) {
    auto flags = ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_FramePadding;
    if (defaultOpen) flags |= ImGuiTreeNodeFlags_DefaultOpen;
    const bool open = ImGui::TreeNodeEx(name, flags, "      %s  (%zu)", name, count);
    if (ImGui::IsItemVisible()) {
        const auto min = ImGui::GetItemRectMin();
        const float x = min.x + ImGui::GetTreeNodeToLabelSpacing();
        const float y = (min.y + ImGui::GetItemRectMax().y) * 0.5f - 6;
        auto* draw = ImGui::GetWindowDrawList();
        const auto color = IM_COL32(151, 174, 195, 255);
        draw->AddRectFilled(ImVec2(x, y), ImVec2(x + 7, y + 4), color, 1.0f);
        draw->AddRectFilled(ImVec2(x, y + 2), ImVec2(x + 16, y + 12), color, 2.0f);
    }
    return open;
}

std::optional<std::string> ChooseAsset(const char* label, AssetType type, const std::string& path,
    const char* emptyLabel = "None", bool allowNone = true) {
    const auto name = path.empty() ? std::string(emptyLabel) : std::filesystem::u8path(path).filename().u8string();
    if (!ImGui::BeginCombo(label, name.c_str())) return {};

    std::optional<std::string> choice;
    if (allowNone && !path.empty() && ImGui::Selectable("None")) choice = "";
    for (const auto* asset : ResourceCatalog::GetInstance().GetAssetsByType(type)) {
        ImGui::PushID(asset->path.c_str());
        const bool selected = path == asset->path;
        if (ImGui::Selectable(asset->name.c_str(), selected) && !selected) choice = asset->path;
        if (selected) ImGui::SetItemDefaultFocus();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s", asset->path.c_str());
        ImGui::PopID();
    }
    ImGui::EndCombo();
    return choice;
}

std::optional<std::string> DroppedAsset(const char* type) {
    const auto* payload = ImGui::AcceptDragDropPayload(type);
    if (!payload || !payload->IsDelivery() || payload->DataSize <= 0) return {};
    return std::string(static_cast<const char*>(payload->Data), static_cast<size_t>(payload->DataSize));
}

bool DragAsset(const AssetInfo& asset, const char* type) {
    if (!ImGui::BeginDragDropSource()) return false;
    ImGui::SetDragDropPayload(type, asset.path.data(), asset.path.size(), ImGuiCond_Once);
    ImGui::TextUnformatted(asset.name.c_str());
    ImGui::EndDragDropSource();
    return true;
}

bool DoubleClick(bool clicked) {
    const auto& io = ImGui::GetIO();
    return clicked && io.MouseReleased[ImGuiMouseButton_Left] && io.MouseClickedLastCount[ImGuiMouseButton_Left] == 2;
}

void SetBaseTexture(MeshRenderer& mesh, std::string path) {
    if (mesh.materialAssetPath.empty()) {
        mesh.textureAssetPath = std::move(path);
        if (mesh.instance) mesh.instance->albedo.reset();
    } else {
        if (!mesh.instance) mesh.instance.emplace();
        mesh.instance->albedo = std::move(path);
    }
}

void AddTextureLayer(MeshRenderer& mesh, std::string path) {
    MaterialLayer layer;
    layer.instance.emplace().albedo = std::move(path);
    mesh.layers.push_back(std::move(layer));
}

void SetSoundPath(AudioSource& sound, const std::string& path) {
    sound.path = path;
    std::error_code error;
    const auto bytes = std::filesystem::file_size(std::filesystem::u8path(path), error);
    // Use the mono PCM size as a conservative limit. The audio worker validates the WAV header.
    sound.streaming = !error && bytes > AudioEngine::MaxClipFrames * sizeof(int16_t);
}

Entity ActiveCamera(World& world) {
    for (const auto entity : world.GetEntitiesWith<Camera, Transform>()) {
        if (world.GetComponent<Camera>(entity)->isActive) return entity;
    }
    return NULL_ENTITY;
}

void ApplyStudioTheme(ImGuiIO& io) {
    io.IniFilename = "aid-studio.ini";
    wchar_t windows[MAX_PATH]{};
    const UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
    if (length && length < MAX_PATH) {
        const auto font = std::filesystem::path(windows) / "Fonts" / "segoeui.ttf";
        std::error_code error;
        if (std::filesystem::is_regular_file(font, error)) io.Fonts->AddFontFromFileTTF(font.u8string().c_str(), 16.0f);
    }

    ImGui::StyleColorsDark();
    auto& style = ImGui::GetStyle();
    style.WindowPadding = ImVec2(12, 10);
    style.FramePadding = ImVec2(9, 5);
    style.ItemSpacing = ImVec2(8, 7);
    style.ItemInnerSpacing = ImVec2(6, 5);
    style.FrameRounding = 4;
    style.GrabRounding = 3;
    style.PopupRounding = 5;
    style.TabRounding = 4;
    style.ScrollbarRounding = 6;
    style.ScrollbarSize = 12;
    style.IndentSpacing = 17;
    style.WindowBorderSize = 1;
    style.SeparatorTextPadding = ImVec2(0, 5);

    auto* c = style.Colors;
    c[ImGuiCol_Text] = ImVec4(0.90f, 0.93f, 0.95f, 1);
    c[ImGuiCol_TextDisabled] = Muted;
    c[ImGuiCol_WindowBg] = ImVec4(0.067f, 0.083f, 0.103f, 1);
    c[ImGuiCol_ChildBg] = ImVec4(0.051f, 0.064f, 0.081f, 1);
    c[ImGuiCol_PopupBg] = ImVec4(0.095f, 0.12f, 0.15f, 1);
    c[ImGuiCol_MenuBarBg] = ImVec4(0.092f, 0.111f, 0.136f, 1);
    c[ImGuiCol_Separator] = c[ImGuiCol_Border] = ImVec4(0.18f, 0.22f, 0.27f, 1);
    c[ImGuiCol_FrameBg] = ImVec4(0.10f, 0.129f, 0.166f, 1);
    c[ImGuiCol_Button] = c[ImGuiCol_FrameBg];
    c[ImGuiCol_ButtonHovered] = ImVec4(0.18f, 0.23f, 0.29f, 1);
    c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_ButtonHovered];
    c[ImGuiCol_ButtonActive] = ImVec4(0.34f, 0.25f, 0.15f, 1);
    c[ImGuiCol_FrameBgActive] = c[ImGuiCol_ButtonActive];
    c[ImGuiCol_Header] = ImVec4(0.26f, 0.21f, 0.15f, 1);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.15f, 0.20f, 0.26f, 1);
    c[ImGuiCol_HeaderActive] = c[ImGuiCol_ButtonActive];
    c[ImGuiCol_CheckMark] = c[ImGuiCol_SliderGrab] = Amber;
    c[ImGuiCol_Tab] = c[ImGuiCol_MenuBarBg];
    c[ImGuiCol_TabHovered] = c[ImGuiCol_ButtonHovered];
    c[ImGuiCol_TabSelected] = ImVec4(0.155f, 0.183f, 0.219f, 1);
    c[ImGuiCol_TabSelectedOverline] = Amber;
    c[ImGuiCol_TabDimmed] = c[ImGuiCol_MenuBarBg];
    c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabSelected];
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_MenuBarBg];
    c[ImGuiCol_DockingPreview] = ImVec4(Amber.x, Amber.y, Amber.z, 0.52f);
    c[ImGuiCol_DockingEmptyBg] = ImVec4(0.038f, 0.055f, 0.075f, 1);
}
}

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
    , m_showAssetBrowser(true)
    , m_showConsole(true)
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
    m_editHistory.reserve(EditHistoryLimit);
    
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
    ApplyStudioTheme(io);
    if (!m_labInteractive) io.IniFilename = nullptr;
    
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
    if (m_labInteractive) AllocateImGuiSrvDescriptor(&initInfo, &m_preview.cpu, &m_preview.gpu);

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
    m_preview = {};
    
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
    PumpMeshDrops(*world);
    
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
    
    CreateMainMenuBar(world);
    CreateDockSpace();
    
    // Создаем панель инструментов
    CreateToolbar(world);
    
    // Создаем панели редактора
    if (m_showSceneHierarchy) {
        CreateSceneHierarchy(world);
    }
    
    if (m_showInspector) {
        CreateInspector(world);
    }
    
    m_viewportHovered = false;
    if (m_showViewport) {
        CreateViewport(world);
    }
    
    if (m_showStatistics) {
        CreateStatistics(world, deltaTime);
    }
    
    if (m_showConsole) {
        CreateConsole();
    }
    CreateScriptPanel(world);
    CreateJobPanel();
    if (m_showAssetBrowser) {
        CreateAssetBrowser(world);
    }
    if (m_labInteractive) CreateMaterialPanel();
    if (m_audio) CreateAudioPanel(*world);
    if (!m_layoutInitialized && m_labInteractive) ImGui::SetWindowFocus("Lab 3 - Materials");
    m_layoutInitialized = true;
    
    const bool editingMaterial = CreateMaterialPreview(*world);
    if (!editingMaterial) HandleGizmo(world);
    if (m_editControl != ImGui::GetActiveID()) m_editControl = 0;
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) m_gizmoEditEntity = NULL_ENTITY;
    if (!editingMaterial) HandleEditShortcuts(world);
}

void EditorGUI::Render() {
    if (!m_initialized) return;
    
    // Render ImGui
    ImGui::Render();
    
    // Получаем command list от рендера для отрисовки ImGui
    auto* d3d12Adapter = dynamic_cast<D3D12Adapter*>(m_renderer);
    if (m_dx12BackendInitialized && d3d12Adapter && d3d12Adapter->GetCommandList()) {
        if (m_preview.visible) {
            const DirectX::XMFLOAT3 eye{0, 0.18f * m_preview.distance, -m_preview.distance};
            d3d12Adapter->BeginMaterialPreview(m_preview.cpu, eye);
            m_renderSystem->DrawMaterialPreview(m_preview.mesh, *d3d12Adapter,
                m_preview.yaw, m_preview.pitch, eye);
            d3d12Adapter->EndMaterialPreview();
        }
        auto* list = d3d12Adapter->GetCommandList();
        ID3D12DescriptorHeap* heaps[] = {d3d12Adapter->GetSRVHeap()};
        list->SetDescriptorHeaps(1, heaps);
        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), list);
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
    if (!ImGui::BeginMainMenuBar()) return;
    if (ImGui::BeginMenu("File")) {
        if (ImGui::MenuItem("New Level", nullptr, false, !m_isPlayMode)) NewScene(world);
        if (ImGui::MenuItem("Open Audio Demo", nullptr, false, m_audio && CanEditScene())) {
            const auto path = (LocateRenderAssets() / "Audio" / "Showcase.json").u8string();
            LoadScene(world, path.c_str());
        }
        if (ImGui::MenuItem("Open Saved Level", nullptr, false, !m_isPlayMode)) LoadScene(world, "saved_scene.json");
        if (ImGui::MenuItem("Open Relay Station", nullptr, false, !m_isPlayMode && m_scripts)) OpenShowcase(world);
        ImGui::Separator();
        if (ImGui::MenuItem("Save Level", nullptr, false, !m_isPlayMode && m_meshDrops.empty())) SaveScene(world, "saved_scene.json");
        if (ImGui::MenuItem("Save Copy", nullptr, false, !m_isPlayMode && m_meshDrops.empty())) SaveScene(world, "saved_scene_as.json");
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Edit")) {
        const bool editable = CanEditScene();
        if (ImGui::MenuItem("Undo", "Ctrl+Z", false, editable && m_editCursor > 0)) UndoEdit(world);
        if (ImGui::MenuItem("Redo", "Ctrl+Y / Ctrl+Shift+Z", false, editable && m_editCursor < m_editHistory.size())) RedoEdit(world);
        ImGui::Separator();
        if (ImGui::MenuItem("Frame Selection", "F", false, m_hasSelectedEntity && !m_isPlayMode)) FrameSelection(world);
        if (ImGui::MenuItem("Delete Selection", "Delete", false, editable && m_hasSelectedEntity)) DeleteSelection(world);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Add", CanEditScene())) {
        if (ImGui::MenuItem("Cube")) CreatePrimitive(world, static_cast<int>(PrimitiveType::Cube), "Cube");
        if (ImGui::MenuItem("Quad")) CreatePrimitive(world, static_cast<int>(PrimitiveType::Quad), "Quad");
        if (ImGui::MenuItem("Triangle")) CreatePrimitive(world, static_cast<int>(PrimitiveType::Triangle), "Triangle");
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Window")) {
        ImGui::MenuItem("Outliner", nullptr, &m_showSceneHierarchy);
        ImGui::MenuItem("Details", nullptr, &m_showInspector);
        ImGui::MenuItem("Viewport", nullptr, &m_showViewport);
        ImGui::MenuItem("Content Browser", nullptr, &m_showAssetBrowser);
        ImGui::MenuItem("Statistics", nullptr, &m_showStatistics);
        ImGui::MenuItem("Console", nullptr, &m_showConsole);
        ImGui::Separator();
        if (ImGui::MenuItem("Reset Layout")) {
            m_showSceneHierarchy = m_showInspector = m_showViewport = m_showAssetBrowser = m_showStatistics = m_showConsole = true;
            m_resetLayout = true;
        }
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
}


void EditorGUI::CreateDockSpace() {
    auto* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("##StudioWorkspace", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking |
        ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar(2);

    const auto flags = ImGuiDockNodeFlags_PassthruCentralNode | ImGuiDockNodeFlags_NoDockingOverCentralNode;
    const ImGuiID workspace = ImGui::GetID("StudioDock");
    auto* root = ImGui::DockBuilderGetNode(workspace);
    ImGuiID bottom = 0;
    if (root && !m_layoutInitialized && !m_resetLayout) {
        // Reuse the saved splitter sizes, even if a lab was detached in an older session.
        // The central node is resolved only after the first DockSpace call.
        for (const char* name : {"Content Browser", "Statistics", "Console", "Lab 1 - Job System"}) {
            const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr(name));
            auto* node = settings ? ImGui::DockBuilderGetNode(settings->DockId) : nullptr;
            if (node && node->IsLeafNode() && !node->IsCentralNode() &&
                ImGui::DockNodeIsInHierarchyOf(node, root)) {
                bottom = node->ID;
                break;
            }
        }
    }
    if (m_resetLayout || !root || (!m_layoutInitialized && !bottom)) {
        m_resetLayout = false;
        m_layoutInitialized = false;
        ImGui::DockBuilderRemoveNode(workspace);
        ImGui::DockBuilderAddNode(workspace, ImGuiDockNodeFlags_DockSpace | flags);
        ImGui::DockBuilderSetNodeSize(workspace, viewport->WorkSize);
        ImGuiID main = workspace, toolbar = 0, right = 0, outliner = 0;
        const auto toolbarFraction = std::clamp(54.0f / viewport->WorkSize.y, 0.045f, 0.25f);
        ImGui::DockBuilderSplitNode(main, ImGuiDir_Up, toolbarFraction, &toolbar, &main);
        ImGui::DockBuilderSplitNode(main, ImGuiDir_Right, 0.245f, &right, &main);
        ImGui::DockBuilderSplitNode(right, ImGuiDir_Up, 0.37f, &outliner, &right);
        ImGui::DockBuilderSplitNode(main, ImGuiDir_Down, 0.22f, &bottom, &main);
        ImGui::DockBuilderGetNode(toolbar)->LocalFlags |= ImGuiDockNodeFlags_NoTabBar;
        ImGui::DockBuilderDockWindow("Toolbar", toolbar);
        ImGui::DockBuilderDockWindow("Outliner", outliner);
        ImGui::DockBuilderDockWindow("Details", right);
    }
    if (!m_layoutInitialized) {
        short order = 0;
        const auto dockTab = [&](const char* name) {
            ImGui::DockBuilderDockWindow(name, bottom);
            if (auto* window = ImGui::FindWindowByName(name)) window->DockOrder = order;
            if (auto* settings = ImGui::FindWindowSettingsByID(ImHashStr(name))) settings->DockOrder = order;
            ++order;
        };
        dockTab("Statistics");
        dockTab("Console");
        if (m_scripts) dockTab("Lab 2 - Scripting");
        dockTab("Lab 1 - Job System");
        dockTab("Content Browser");
        if (m_labInteractive) dockTab("Lab 3 - Materials");
        if (m_audio) dockTab("Lab 4 - Audio");
        ImGui::DockBuilderFinish(workspace);
    }
    ImGui::DockSpace(workspace, ImVec2(0, 0), flags);
    const float previousX = m_viewportX, previousY = m_viewportY;
    const float previousWidth = m_viewportWidth, previousHeight = m_viewportHeight;
    m_viewportWidth = m_viewportHeight = 0.0f;
    if (const auto* center = ImGui::DockBuilderGetCentralNode(workspace); center && m_showViewport) {
        m_viewportX = center->Pos.x;
        m_viewportY = center->Pos.y;
        m_viewportWidth = center->Size.x;
        m_viewportHeight = center->Size.y;
        m_viewportRenderX = center->Pos.x - viewport->Pos.x;
        m_viewportRenderY = center->Pos.y - viewport->Pos.y;
    }
    if (m_renderSystem && (previousX != m_viewportX || previousY != m_viewportY ||
        previousWidth != m_viewportWidth || previousHeight != m_viewportHeight)) {
        m_renderSystem->InvalidateView();
    }
    ImGui::End();
}


void EditorGUI::CreateSceneHierarchy(World* world) {
    if (ImGui::Begin("Outliner", &m_showSceneHierarchy)) {
        static ImGuiTextFilter filter;
        filter.Draw("##FindEntity", -FLT_MIN);
        if (!filter.IsActive() && ImGui::IsItemVisible() && !ImGui::IsItemActive()) {
            const auto min = ImGui::GetItemRectMin();
            ImGui::GetWindowDrawList()->AddText(ImVec2(min.x + 9, min.y + 5), ImGui::GetColorU32(Muted), "Search scene and assets");
        }

        struct Folder {
            const char* name;
            std::vector<Entity> entities;
        };
        Folder gameplay{"Gameplay"}, cameras{"Cameras"}, meshes{"Meshes"}, primitives{"Primitives"};
        Folder audio{"Audio emitters"}, other{"Other objects"};
        for (const Entity id : world->GetAllEntities()) {
            const auto* tag = world->GetComponent<Tag>(id);
            if (!filter.PassFilter(tag ? tag->name.c_str() : "Entity")) continue;

            if (world->HasComponent<Camera>(id)) cameras.entities.push_back(id);
            else if (world->HasComponent<ScriptBehaviors>(id)) gameplay.entities.push_back(id);
            else if (const auto* mesh = world->GetComponent<MeshRenderer>(id)) {
                auto& folder = mesh->meshAssetPath.empty() ? primitives : meshes;
                folder.entities.push_back(id);
            } else if (world->HasComponent<AudioEmitter>(id)) audio.entities.push_back(id);
            else other.entities.push_back(id);
        }

        if (ImGui::BeginChild("##OutlinerItems")) {
            ImGui::PushID(filter.IsActive() ? "Filtered" : "Scene");
            const auto entityFolder = [&](const Folder& folder) {
                const auto& entities = folder.entities;
                if (entities.empty() || !OpenOutlinerFolder(folder.name, entities.size(), true)) return;
                ImGuiListClipper clipper;
                clipper.Begin(static_cast<int>(entities.size()), ImGui::GetTextLineHeightWithSpacing());
                while (clipper.Step()) for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                    const Entity id = entities[static_cast<size_t>(row)];
                    const auto* tag = world->GetComponent<Tag>(id);
                    const auto* hierarchy = world->GetComponent<Hierarchy>(id);
                    const auto name = tag ? tag->name : "Entity " + std::to_string(id);
                    ImGui::PushID(static_cast<int>(id));
                    const bool child = hierarchy && hierarchy->HasParent();
                    if (child) ImGui::Indent();
                    if (ImGui::Selectable(name.c_str(), m_hasSelectedEntity && id == m_selectedEntity)) {
                        m_selectedEntity = id;
                        m_hasSelectedEntity = true;
                    }
                    if (CanEditScene() && ImGui::BeginDragDropTarget()) {
                        AcceptObjectDrop(*world, id);
                        ImGui::EndDragDropTarget();
                    }
                    if (child) ImGui::Unindent();
                    ImGui::PopID();
                }
                ImGui::TreePop();
            };
            entityFolder(gameplay);
            if (m_labInteractive) {
                const auto assetFolder = [&](const char* name, AssetType type) {
                    auto assets = ResourceCatalog::GetInstance().GetAssetsByType(type);
                    assets.erase(std::remove_if(assets.begin(), assets.end(), [&](const AssetInfo* asset) {
                        return !filter.PassFilter(asset->name.c_str());
                    }), assets.end());
                    if (assets.empty() || !OpenOutlinerFolder(name, assets.size(), filter.IsActive())) return;
                    for (const auto* asset : assets) {
                        ImGui::PushID(asset->path.c_str());
                        const bool clicked = ImGui::Selectable(asset->name.c_str(),
                            type == AssetType::Material && m_preview.open && m_preview.mesh.materialAssetPath == asset->path);
                        if (type == AssetType::Material) HandleMaterialAsset(*asset, clicked);
                        else HandlePlaceableAsset(*world, *asset, clicked);
                        ImGui::PopID();
                    }
                    ImGui::TreePop();
                };
                assetFolder("Model assets", AssetType::Mesh);
                assetFolder("Materials", AssetType::Material);
            }

            CreateScriptAssets(filter);
            for (const auto* folder : {&cameras, &meshes, &primitives, &audio, &other}) entityFolder(*folder);
            ImGui::PopID();
        }
        ImGui::EndChild();
    }
    ImGui::End();
}

void EditorGUI::CreateScriptAssets(const ImGuiTextFilter& filter) {
    if (!m_scripts) return;
    std::vector<const ScriptBehavior*> assets;
    for (const auto& asset : m_scripts->Assets()) {
        if (!filter.IsActive() || filter.PassFilter((asset.file + " / " + asset.className).c_str())) assets.push_back(&asset);
    }
    if (assets.empty() && filter.IsActive()) return;
    if (!OpenOutlinerFolder("Scripts", assets.size(), true)) return;

    if (assets.empty()) ImGui::TextDisabled("No behavior classes loaded");
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(assets.size()), ImGui::GetTextLineHeightWithSpacing());
    while (clipper.Step()) for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
        const auto& asset = *assets[static_cast<size_t>(row)];
        const std::string label = asset.file + " / " + asset.className;
        ImGui::PushID(asset.file.c_str());
        ImGui::Selectable(label.c_str());
        DragScript(asset);
        HandleScriptOpen(asset.file);
        ImGui::PopID();
    }
    ImGui::TreePop();
}

void EditorGUI::HandleMaterialAsset(const AssetInfo& asset, bool clicked) {
    if (!m_labInteractive) return;
    // Wait for the second click to finish so a quick second drag still starts normally.
    if (DoubleClick(clicked)) OpenMaterialPreview(asset.path);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::SetTooltip("%s\nDouble-click to preview. Drag onto a mesh or another material.", asset.path.c_str());
    }
    if (!DragAsset(asset, MaterialAssetPayload) && ImGui::BeginDragDropTarget()) {
        if (auto path = DroppedAsset(MaterialAssetPayload)) {
            OpenMaterialPreview(asset.path);
            m_preview.mesh.layers.push_back({std::move(*path)});
        } else if (auto texture = DroppedAsset(TextureAssetPayload)) {
            OpenMaterialPreview(asset.path);
            SetBaseTexture(m_preview.mesh, std::move(*texture));
        }
        ImGui::EndDragDropTarget();
    }
}

void EditorGUI::HandlePlaceableAsset(World& world, const AssetInfo& asset, bool clicked) {
    const bool audio = asset.type == AssetType::Audio;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::SetTooltip("%s\n%s", asset.path.c_str(), audio
            ? "Drag into the viewport to place a sound. Drop on an Outliner row to attach it."
            : "Drag into the viewport to place a new object.");
    }
    if (!CanEditScene() || !m_renderSystem) return;
    if (DoubleClick(clicked)) {
        if (const auto hit = m_renderSystem->TraceViewport(world, 0.5f, 0.5f))
            PlaceAsset(world, asset.type, asset.path, hit->position);
    }
    DragAsset(asset, audio ? AudioAssetPayload : MeshAssetPayload);
}

void EditorGUI::PlaceAsset(World& world, AssetType type, const std::string& path, const DirectX::XMFLOAT3& position) {
    if (type == AssetType::Mesh && m_resources) {
        if (auto resource = m_resources->Request(path, ResourceKind::Mesh, JobPriority::High)) {
            m_meshDrops.push_back({std::move(resource), position});
            PumpMeshDrops(world);
        }
    } else if (type == AssetType::Audio && m_audio) {
        SceneEntityData data;
        data.tag = std::filesystem::u8path(path).stem().u8string();
        data.transform.emplace().position = {position.x, position.y, position.z};
        SetSoundPath(data.emitter.emplace().sound, path);
        m_selectedEntity = CreateSceneEntity(world, data);
        m_hasSelectedEntity = true;
        RecordEntityEdit(world, m_selectedEntity, false);
    }
}

void EditorGUI::AcceptObjectDrop(World& world, Entity entity) {
    const auto* payload = ImGui::GetDragDropPayload();
    if (!payload || !world.IsEntityValid(entity)) return;
    if (payload->IsDataType(ScriptAssetPayload)) {
        AcceptScriptDrop(world, entity);
        return;
    }
    if (payload->IsDataType(AudioAssetPayload)) {
        if (m_audio && world.HasComponent<Transform>(entity)) {
            if (auto path = DroppedAsset(AudioAssetPayload)) {
                AudioEmitter emitter;
                if (const auto* current = world.GetComponent<AudioEmitter>(entity)) emitter = *current;
                SetSoundPath(emitter.sound, *path);
                ChangeEmitter(world, entity, std::move(emitter));
                m_selectedEntity = entity;
                m_hasSelectedEntity = true;
            }
        }
        return;
    }

    auto* mesh = world.GetComponent<MeshRenderer>(entity);
    if (!mesh) return;
    const bool texture = payload->IsDataType(TextureAssetPayload);
    auto path = DroppedAsset(texture ? TextureAssetPayload : MaterialAssetPayload);
    if (!path) return;
    m_selectedEntity = entity;
    m_hasSelectedEntity = true;
    RecordComponentEdit(*mesh);
    if (texture) {
        if (ImGui::GetIO().KeyShift) AddTextureLayer(*mesh, std::move(*path));
        else SetBaseTexture(*mesh, std::move(*path));
    } else if (mesh->materialAssetPath.empty()) {
        mesh->materialAssetPath = std::move(*path);
        mesh->instance.reset();
    } else {
        mesh->layers.push_back({std::move(*path)});
    }
}

void EditorGUI::PumpMeshDrops(World& world) {
    for (auto it = m_meshDrops.begin(); it != m_meshDrops.end();) {
        const auto& resource = it->resource;
        if (resource->state == ResourceState::Failed || resource->state == ResourceState::Cancelled) {
            LOG_ERROR("Cannot place " + resource->path + ": " + resource->error);
        } else if (resource->state == ResourceState::Ready && resource->bounds) {
            const auto& bounds = *resource->bounds;
            SceneEntityData data;
            data.tag = std::filesystem::u8path(resource->path).stem().u8string();
            // Match the scale used by the Lab 1 batch for textbook meshes.
            const float scale = std::filesystem::u8path(resource->path).extension() == ".txt" ? 0.25f : 1.0f;
            auto& transform = data.transform.emplace();
            transform.scale = {scale, scale, scale};
            transform.position = {
                it->position.x - (bounds.minimum[0] + bounds.maximum[0]) * 0.5f * scale,
                it->position.y - bounds.minimum[1] * scale,
                it->position.z - (bounds.minimum[2] + bounds.maximum[2]) * 0.5f * scale
            };
            data.mesh.emplace().mesh = resource->path;
            const Entity entity = CreateSceneEntity(world, data);
            auto* mesh = world.GetComponent<MeshRenderer>(entity);
            mesh->meshResource = resource;
            mesh->requestedMeshPath = resource->path;
            RecordEntityEdit(world, entity, false);
            m_selectedEntity = entity;
            m_hasSelectedEntity = true;
        } else {
            ++it;
            continue;
        }
        it = m_meshDrops.erase(it);
    }
}

void EditorGUI::DragScript(const ScriptBehavior& asset) {
    if (!CanEditScene() || !ImGui::BeginDragDropSource()) return;
    const auto reference = asset.file + '\0' + asset.className;
    ImGui::SetDragDropPayload(ScriptAssetPayload, reference.data(), reference.size(), ImGuiCond_Once);
    ImGui::Text("%s / %s", asset.file.c_str(), asset.className.c_str());
    ImGui::EndDragDropSource();
}

void EditorGUI::HandleScriptOpen(const std::string& file) {
    bool open = ImGui::IsItemHovered() && !ImGui::IsItemToggledOpen() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
    const bool showPath = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort);
    if (ImGui::BeginPopupContextItem()) {
        if (ImGui::MenuItem("Open in editor")) open = true;
        ImGui::EndPopup();
    }
    if (!open && !showPath) return;

    const auto path = m_scripts->AssetRoot() / "scripts" / std::filesystem::u8path(file);
    if (showPath) ImGui::SetTooltip("%s\nDouble-click to open in editor", path.u8string().c_str());
    if (open) {
        const auto owner = static_cast<HWND>(ImGui::GetWindowViewport()->PlatformHandleRaw);
        if (!OpenInTextEditor(owner, path)) LOG_ERROR("Could not open script in editor: " + path.u8string());
    }
}

void EditorGUI::AcceptScriptDrop(World& world, Entity entity) {
    if (!m_scripts || !world.IsEntityValid(entity)) return;
    const auto* payload = ImGui::AcceptDragDropPayload(ScriptAssetPayload);
    if (!payload || !payload->IsDelivery()) return;
    const std::string_view reference(static_cast<const char*>(payload->Data), static_cast<size_t>(payload->DataSize));
    const size_t separator = reference.find('\0');
    if (separator == std::string_view::npos) return;

    const auto& assets = m_scripts->Assets();
    const auto asset = std::find_if(assets.begin(), assets.end(), [&](const ScriptBehavior& script) {
        return script.file == reference.substr(0, separator) && script.className == reference.substr(separator + 1);
    });
    if (asset == assets.end()) return;

    const auto* existing = world.GetComponent<ScriptBehaviors>(entity);
    ScriptBehaviors bindings = existing ? *existing : ScriptBehaviors{};
    if (std::none_of(bindings.begin(), bindings.end(), [&](const ScriptBehavior& binding) { return binding.Matches(*asset); })) {
        bindings.push_back(*asset);
        ChangeScripts(world, entity, std::move(bindings));
    }
    m_selectedEntity = entity;
    m_hasSelectedEntity = true;
}

void EditorGUI::ChangeScripts(World& world, Entity entity, ScriptBehaviors bindings) {
    SceneEdit edit{entity, [entity, next = std::move(bindings)](World& target) mutable {
        if (auto* current = target.GetComponent<ScriptBehaviors>(entity)) {
            current->swap(next);
            if (current->empty()) target.RemoveComponent<ScriptBehaviors>(entity);
        } else if (!next.empty()) {
            target.AddComponent(entity, next);
            next.clear();
        }
    }};
    edit.toggle(world);
    RecordEdit(std::move(edit));
}

void EditorGUI::ChangeEmitter(World& world, Entity entity, std::optional<AudioEmitter> emitter) {
    SceneEdit edit{entity, [entity, next = std::move(emitter)](World& target) mutable {
        if (auto* current = target.GetComponent<AudioEmitter>(entity)) {
            if (next) std::swap(*current, *next);
            else {
                next = *current;
                target.RemoveComponent<AudioEmitter>(entity);
            }
        } else if (next) {
            target.AddComponent(entity, *next);
            next.reset();
        }
    }};
    edit.toggle(world);
    RecordEdit(std::move(edit));
}

template<typename Component>
void EditorGUI::RecordComponentEdit(const Component& component, uint32_t control) {
    if (!CanEditScene()) return;
    const Entity entity = m_selectedEntity;
    if (control && control == m_editControl && m_editCursor && m_editHistory[m_editCursor - 1].entity == entity) return;

    RecordEdit({entity, [entity, previous = component](World& world) mutable {
        if (auto* current = world.GetComponent<Component>(entity)) std::swap(*current, previous);
    }});
    m_editControl = control;
}

template<typename Component>
void EditorGUI::RecordInspectorEdit(const Component& component) {
    RecordComponentEdit(component, ImGui::IsItemActive() ? ImGui::GetActiveID() : 0);
}

template<typename Component, typename Value, typename Widget>
void EditorGUI::EditInspectorValue(const Component& component, Value& field, Widget widget) {
    Value value = field;
    if (widget(value) && value != field) {
        RecordInspectorEdit(component);
        field = std::move(value);
    }
}

void EditorGUI::CreateScriptInspector(World& world) {
    const Entity entity = m_selectedEntity;
    const bool editable = CanEditScene();
    const bool open = ImGui::CollapsingHeader("Script Behavior", ImGuiTreeNodeFlags_DefaultOpen);
    if (editable && ImGui::BeginDragDropTarget()) {
        AcceptScriptDrop(world, entity);
        ImGui::EndDragDropTarget();
    }
    if (!open) return;

    auto* bindings = world.GetComponent<ScriptBehaviors>(entity);
    if (!bindings) {
        if (editable) ImGui::TextDisabled("Drop an Outliner script on this header");
        return;
    }

    std::optional<size_t> remove;
    for (size_t index = 0; index < bindings->size(); ++index) {
        auto& script = (*bindings)[index];
        ImGui::PushID(static_cast<int>(index));
        if (ImGui::TreeNodeEx("##Binding", ImGuiTreeNodeFlags_DefaultOpen, "%s / %s", script.file.c_str(), script.className.c_str())) {
            ImGui::BeginDisabled(!editable);
            for (auto& [name, value] : script.fields) {
                if (auto* number = std::get_if<double>(&value)) {
                    double input = *number;
                    if (ImGui::InputDouble(name.c_str(), &input, 0.1, 1.0, "%.3f") && std::isfinite(input) && input != *number) {
                        RecordInspectorEdit(*bindings);
                        *number = input;
                    }
                } else if (auto* flag = std::get_if<bool>(&value)) {
                    EditInspectorValue(*bindings, *flag, [&](bool& field) { return ImGui::Checkbox(name.c_str(), &field); });
                } else {
                    EditInspectorValue(*bindings, std::get<std::string>(value), [&](std::string& field) {
                        return ImGui::InputText(name.c_str(), &field);
                    });
                }
            }
            if (ImGui::SmallButton("Remove")) remove = index;
            ImGui::EndDisabled();
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (remove) {
        auto updated = *bindings;
        updated.erase(updated.begin() + *remove);
        ChangeScripts(world, entity, std::move(updated));
    }
}

void EditorGUI::EditMaterialParameters(MeshRenderer& mesh, const std::string& path,
    std::optional<MaterialOverrides>& instance, bool preview, bool layer) {
    if (!m_renderSystem) return;
    const bool textureLayer = layer && path.empty();
    if (!preview && !textureLayer && ImGui::Button(instance ? "Remove instance" : "Create instance")) {
        RecordComponentEdit(mesh);
        if (instance) instance.reset();
        else instance.emplace();
    }

    auto edit = [&]() -> MaterialOverrides& {
        if (!preview) RecordInspectorEdit(mesh);
        if (!instance) instance.emplace();
        return *instance;
    };
    auto values = layer ? m_renderSystem->EditableMaterial(path, instance) : m_renderSystem->EditableMaterial(mesh);
    const bool surface = m_renderer->HasSurfaceInputs(values.pipeline);
    if (surface) {
        int mode = static_cast<int>(values.pipeline.blendMode);
        if (ImGui::Combo("Blend Mode", &mode, BlendModeNames, IM_ARRAYSIZE(BlendModeNames))) {
            values.pipeline.blendMode = static_cast<BlendMode>(mode);
            edit().blendMode = values.pipeline.blendMode;
        }
    }

    const float valueWidth = ImGui::GetContentRegionAvail().x * 0.44f;
    const auto beginRow = [&](const char* label) {
        ImGui::PushID(label);
        ImGui::BeginGroup();
        ImGui::TextUnformatted(label);
        ImGui::SetNextItemWidth(valueWidth);
    };
    const auto textureSlot = [&](const std::string& current, bool allowNone = true) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-FLT_MIN);
        auto chosen = ChooseAsset("##Texture", AssetType::Texture, current, "+ Texture", allowNone);
        ImGui::EndGroup();
        if ((preview || CanEditScene()) && ImGui::BeginDragDropTarget()) {
            if (auto texture = DroppedAsset(TextureAssetPayload)) chosen = std::move(texture);
            ImGui::EndDragDropTarget();
        }
        ImGui::PopID();
        return chosen;
    };

    beginRow("Base Color");
    const bool colorChanged = surface
        ? ImGui::ColorEdit3("##Value", values.tint.data(), ImGuiColorEditFlags_NoLabel)
        : ImGui::ColorEdit4("##Value", values.tint.data(), ImGuiColorEditFlags_NoLabel);
    if (colorChanged) edit().tint = values.tint;
    if (auto texture = textureSlot(values.albedo, !textureLayer)) {
        if (layer) edit().albedo = std::move(*texture);
        else {
            if (!preview) RecordComponentEdit(mesh);
            SetBaseTexture(mesh, std::move(*texture));
        }
    }

    if (surface) {
        const auto map = [&](SurfaceMap slot) {
            const size_t index = static_cast<size_t>(slot);
            if (auto texture = textureSlot(values.maps[index])) {
                auto& overrides = edit();
                if (slot == SurfaceMap::Opacity && !texture->empty() && values.pipeline.blendMode == BlendMode::Opaque)
                    overrides.blendMode = BlendMode::Translucent;
                overrides.maps[index] = std::move(*texture);
            }
        };
        const auto factor = [&](const char* name, float& value, float maximum = 1.0f) {
            beginRow(name);
            return ImGui::SliderFloat("##Value", &value, 0, maximum, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        };

        if (factor("Metallic", values.metallic)) edit().metallic = values.metallic;
        map(SurfaceMap::Metallic);
        if (factor("Roughness", values.roughness)) edit().roughness = values.roughness;
        map(SurfaceMap::Roughness);
        if (factor("Normal", values.normalStrength, 2)) edit().normalStrength = values.normalStrength;
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Normal strength. The map is sampled in linear space (sRGB off).");
        map(SurfaceMap::Normal);
        beginRow("Emissive Color");
        if (ImGui::ColorEdit3("##Value", values.emissiveColor.data(),
            ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR)) {
            for (float& channel : values.emissiveColor) channel = std::clamp(channel, 0.0f, 65504.0f);
            edit().emissiveColor = values.emissiveColor;
        }
        map(SurfaceMap::Emissive);
        if (factor("Ambient Occlusion", values.ambientOcclusion)) edit().ambientOcclusion = values.ambientOcclusion;
        map(SurfaceMap::AmbientOcclusion);

        beginRow("Opacity");
        float alpha = values.opacity * values.tint[3];
        ImGui::BeginDisabled(!layer && values.pipeline.blendMode == BlendMode::Opaque);
        if (ImGui::SliderFloat("##Value", &alpha, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
            auto& overrides = edit();
            overrides.opacity = alpha;
            values.tint[3] = 1;
            overrides.tint = values.tint;
        }
        ImGui::EndDisabled();
        map(SurfaceMap::Opacity);
        if (values.pipeline.blendMode == BlendMode::Masked &&
            ImGui::SliderFloat("Mask cutoff", &values.opacityCutoff, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp))
            edit().opacityCutoff = values.opacityCutoff;
    }

    if (ImGui::SliderFloat("Lighting", &values.lighting, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
        edit().lighting = values.lighting;
    }
    if (ImGui::DragFloat("UV scale", &values.uvScale, 0.05f, 0.01f, 128, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
        edit().uvScale = values.uvScale;
    }
    ImGui::PushID("ShaderScalar");
    for (const auto& param : m_renderer->Parameters(values.pipeline)) {
        float& value = values.scalars.at(param.name);
        if (ImGui::DragFloat(param.name.c_str(), &value, 0.01f) && std::isfinite(value))
            edit().scalars[param.name] = value;
    }
    ImGui::PopID();
    if (instance && ImGui::Button("Inherit all")) {
        if (!preview) RecordComponentEdit(mesh);
        if (textureLayer) {
            auto texture = std::move(instance->albedo);
            instance.emplace().albedo = std::move(texture);
        } else if (preview) instance.reset();
        else *instance = {};
    }

    const auto& error = m_renderSystem->MaterialError(path, &values);
    if (!error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.4f, 0.4f, 1));
        ImGui::TextWrapped("%s", error.c_str());
        ImGui::PopStyleColor();
    }
}

void EditorGUI::EditMaterialLayers(MeshRenderer& mesh, bool preview) {
    ImGui::SeparatorText("Layers");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (auto path = ChooseAsset("##AddLayer", AssetType::Material, {}, "+ Add layer")) {
        if (!preview) RecordComponentEdit(mesh);
        mesh.layers.push_back({std::move(*path)});
    }
    if ((preview || CanEditScene()) && ImGui::BeginDragDropTarget()) {
        if (auto texture = DroppedAsset(TextureAssetPayload)) {
            if (!preview) RecordComponentEdit(mesh);
            AddTextureLayer(mesh, std::move(*texture));
        }
        ImGui::EndDragDropTarget();
    }
    for (size_t i = 0; i < mesh.layers.size(); ++i) {
        auto& layer = mesh.layers[i];
        ImGui::PushID(static_cast<int>(i));
        const auto& path = layer.materialAssetPath.empty() && layer.instance && layer.instance->albedo
            ? *layer.instance->albedo : layer.materialAssetPath;
        const auto label = std::to_string(i + 1) + "  " + (path.empty() ? "Built-in" : std::filesystem::u8path(path).filename().u8string());
        if (ImGui::CollapsingHeader(label.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
            if (auto choice = ChooseAsset("Material", AssetType::Material, layer.materialAssetPath, "Built-in", false)) {
                if (!preview) RecordComponentEdit(mesh);
                layer.materialAssetPath = std::move(*choice);
                layer.instance.reset();
            }
            float opacity = layer.opacity;
            if (ImGui::SliderFloat("Opacity", &opacity, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
                if (!preview) RecordInspectorEdit(mesh);
                layer.opacity = opacity;
            }
            ImGui::BeginDisabled(i == 0);
            const bool up = ImGui::ArrowButton("##Up", ImGuiDir_Up);
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(i + 1 == mesh.layers.size());
            const bool down = ImGui::ArrowButton("##Down", ImGuiDir_Down);
            ImGui::EndDisabled();
            ImGui::SameLine();
            const bool remove = ImGui::Button("Remove");
            if (up || down || remove) {
                if (!preview) RecordComponentEdit(mesh);
                if (remove) mesh.layers.erase(mesh.layers.begin() + i);
                else std::swap(layer, mesh.layers[up ? i - 1 : i + 1]);
                ImGui::PopID();
                break;
            }
            if (ImGui::TreeNode("Parameters")) {
                EditMaterialParameters(mesh, layer.materialAssetPath, layer.instance, preview, true);
                ImGui::TreePop();
            }
        }
        ImGui::PopID();
    }
}

void EditorGUI::OpenMaterialPreview(const std::string& path, const MeshRenderer* source) {
    if (!m_renderSystem || !m_preview.gpu.ptr || (path.empty() && !source)) return;
    if (!m_preview.open || m_preview.mesh.materialAssetPath != path || source) {
        m_preview.mesh = {};
        m_preview.mesh.materialAssetPath = path;
        if (source) {
            m_preview.mesh.color = source->color;
            m_preview.mesh.textureAssetPath = source->textureAssetPath;
            m_preview.mesh.instance = source->instance;
            m_preview.mesh.layers = source->layers;
        }
    }
    m_preview.open = true;
    m_preview.focus = true;
}

bool EditorGUI::CreateMaterialPreview(World& world) {
    m_preview.visible = false;
    if (!m_preview.open) return false;
    auto& mesh = m_preview.mesh;
    const auto* main = ImGui::GetMainViewport();
    ImGuiWindowClass windowClass;
    windowClass.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoAutoMerge;
    windowClass.ParentViewportId = main->ID;
    ImGui::SetNextWindowClass(&windowClass);
    ImGui::SetNextWindowPos(main->GetCenter(), ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(900, 660), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(560, 340), ImVec2(FLT_MAX, FLT_MAX));
    if (m_preview.focus) ImGui::SetNextWindowFocus();
    m_preview.focus = false;

    const auto name = mesh.materialAssetPath.empty() ? "Built-in" : std::filesystem::u8path(mesh.materialAssetPath).filename().u8string();
    const auto title = "Material - " + name + "###MaterialPreview";
    const bool visible = ImGui::Begin(title.c_str(), &m_preview.open, ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse);
    const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    m_preview.visible = visible && m_preview.open;
    if (m_preview.visible) {
        const auto size = ImGui::GetContentRegionAvail();
        const float panelWidth = std::clamp(size.x * 0.42f, 270.0f, 390.0f);
        const float previewWidth = size.x - panelWidth - ImGui::GetStyle().ItemSpacing.x;
        if (ImGui::BeginChild("##MaterialView", ImVec2(previewWidth, 0), ImGuiChildFlags_None,
                ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            const auto space = ImGui::GetContentRegionAvail();
            const float height = space.y - ImGui::GetFrameHeightWithSpacing();
            const float side = std::max(1.0f, std::min(space.x, height));
            const auto origin = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos(ImVec2(origin.x + (space.x - side) * 0.5f, origin.y + (height - side) * 0.5f));
            ImGui::InvisibleButton("##Sphere", ImVec2(side, side));
            ImGui::GetWindowDrawList()->AddImage(static_cast<ImTextureID>(m_preview.gpu.ptr),
                ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
            const auto& io = ImGui::GetIO();
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
                m_preview.yaw += io.MouseDelta.x * 0.01f;
                m_preview.pitch = std::clamp(m_preview.pitch + io.MouseDelta.y * 0.01f, -1.5f, 1.5f);
            }
            if (ImGui::IsItemHovered() && io.MouseWheel != 0) {
                m_preview.distance = std::clamp(m_preview.distance * std::pow(0.9f, io.MouseWheel), 2.5f, 7.5f);
            }
            if (ImGui::BeginDragDropTarget()) {
                if (auto path = DroppedAsset(MaterialAssetPayload)) mesh.layers.push_back({std::move(*path)});
                else if (auto texture = DroppedAsset(TextureAssetPayload)) {
                    if (io.KeyShift) AddTextureLayer(mesh, std::move(*texture));
                    else SetBaseTexture(mesh, std::move(*texture));
                }
                ImGui::EndDragDropTarget();
            }
            ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height));
            if (ImGui::Button("Reset view")) {
                m_preview.yaw = 0.3f;
                m_preview.pitch = -0.15f;
                m_preview.distance = 3.9f;
            }
            ImGui::SameLine();
            ImGui::TextDisabled("Drag to rotate   Wheel to zoom");
        }
        ImGui::EndChild();
        ImGui::SameLine();
        if (ImGui::BeginChild("##MaterialControls", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar)) {
            auto* target = m_hasSelectedEntity && world.IsEntityValid(m_selectedEntity)
                ? world.GetComponent<MeshRenderer>(m_selectedEntity) : nullptr;
            const auto* tag = target ? world.GetComponent<Tag>(m_selectedEntity) : nullptr;
            if (target) ImGui::TextColored(Amber, "%s", tag ? tag->name.c_str() : "Selected object");
            else ImGui::TextDisabled("Select a mesh in the Outliner");
            ImGui::BeginDisabled(!target || !CanEditScene());
            if (ImGui::Button("Apply to selected")) {
                RecordComponentEdit(*target);
                target->materialAssetPath = mesh.materialAssetPath;
                if (mesh.materialAssetPath.empty()) target->textureAssetPath = mesh.textureAssetPath;
                target->instance = mesh.instance;
                target->layers = mesh.layers;
            }
            if (!mesh.materialAssetPath.empty()) {
                ImGui::SameLine();
                if (ImGui::Button(mesh.layers.empty() ? "Add as layer" : "Append stack")) {
                    RecordComponentEdit(*target);
                    target->layers.push_back({mesh.materialAssetPath, 0.5f, mesh.instance});
                    target->layers.insert(target->layers.end(), mesh.layers.begin(), mesh.layers.end());
                }
            }
            ImGui::EndDisabled();
            ImGui::Separator();
            if (ImGui::BeginChild("##MaterialProperties", ImVec2(0, 0))) {
                ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.62f);
                if (ImGui::CollapsingHeader(name.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
                    EditMaterialParameters(mesh, mesh.materialAssetPath, mesh.instance, true);
                }
                EditMaterialLayers(mesh, true);
                ImGui::PopItemWidth();
            }
            ImGui::EndChild();
        }
        ImGui::EndChild();
    }
    ImGui::End();
    return focused;
}

void EditorGUI::CreateAudioInspector(World& world) {
    auto* emitter = world.GetComponent<AudioEmitter>(m_selectedEntity);
    if (!emitter || !ImGui::TreeNodeEx("Audio emitter", ImGuiTreeNodeFlags_DefaultOpen)) return;
    ImGui::BeginDisabled(!CanEditScene());
    auto& sound = emitter->sound;
    auto path = ChooseAsset("Sound", AssetType::Audio, sound.path, "None", false);
    if (CanEditScene() && ImGui::BeginDragDropTarget()) {
        if (auto dropped = DroppedAsset(AudioAssetPayload)) path = std::move(dropped);
        ImGui::EndDragDropTarget();
    }
    if (path && *path != sound.path) {
        RecordComponentEdit(*emitter);
        SetSoundPath(sound, *path);
    }
    EditInspectorValue(*emitter, sound.gain, [](float& v) {
        return ImGui::SliderFloat("Gain", &v, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    });
    EditInspectorValue(*emitter, sound.bus, [](AudioBus& bus) {
        int index = bus == AudioBus::Ambience ? 0 : 1;
        if (!ImGui::Combo("Bus", &index, "Ambience\0SFX\0")) return false;
        bus = index == 0 ? AudioBus::Ambience : AudioBus::Sfx;
        return true;
    });
    EditInspectorValue(*emitter, sound.priority, [](int& v) {
        return ImGui::SliderInt("Priority", &v, 0, 3, "%d", ImGuiSliderFlags_AlwaysClamp);
    });
    EditInspectorValue(*emitter, sound.loop, [](bool& v) { return ImGui::Checkbox("Loop", &v); });
    ImGui::SameLine();
    EditInspectorValue(*emitter, sound.streaming, [](bool& v) { return ImGui::Checkbox("Streaming", &v); });
    EditInspectorValue(*emitter, sound.spatial, [](bool& v) { return ImGui::Checkbox("3D sound", &v); });
    ImGui::SameLine();
    if (sound.spatial) {
        const auto camera = ActiveCamera(world);
        if (camera != NULL_ENTITY) {
            const auto& eye = world.GetComponent<Transform>(camera)->position;
            const auto position = WorldPosition(world, m_selectedEntity);
            const float distance = std::hypot(eye.x - position.x, eye.y - position.y, eye.z - position.z);
            const float attenuation = sound.DistanceGain(distance);
            ImGui::TextColored(attenuation > 0 ? Muted : Amber, "Camera %.1f  |  %.0f%%", distance, attenuation * 100);
        }
        EditInspectorValue(*emitter, sound.radius, [](float& v) {
            return ImGui::DragFloat("Radius", &v, 0.05f, AudioSource::MinRadius, AudioSource::MaxRadius,
                "%.2f", ImGuiSliderFlags_AlwaysClamp) && std::isfinite(v);
        });
    } else {
        ImGui::TextDisabled("2D / Background");
    }
    if (ImGui::Button("Remove audio")) ChangeEmitter(world, m_selectedEntity, std::nullopt);
    ImGui::EndDisabled();
    ImGui::TreePop();
}

void EditorGUI::CreateInspector(World* world) {
    if (ImGui::Begin("Details", &m_showInspector)) {
        if (m_hasSelectedEntity && world->IsEntityValid(m_selectedEntity)) {
            ImGui::PushID(static_cast<int>(m_selectedEntity));
            const auto* name = world->GetComponent<Tag>(m_selectedEntity);
            ImGui::TextColored(Amber, "%s", name ? name->name.c_str() : "Entity");
            ImGui::TextDisabled("Entity %u", m_selectedEntity);
            ImGui::Separator();
            // Transform компонент
            if (auto* transform = world->GetComponent<Transform>(m_selectedEntity)) {
                if (ImGui::TreeNodeEx("Transform", ImGuiTreeNodeFlags_DefaultOpen)) {
                    float pos[3] = { transform->position.x, transform->position.y, transform->position.z };
                    if (ImGui::DragFloat3("Position", pos, 0.1f)) {
                        RecordInspectorEdit(*transform);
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
                        RecordInspectorEdit(*transform);
                        transform->rotation.x = DirectX::XMConvertToRadians(rot[0]);
                        transform->rotation.y = DirectX::XMConvertToRadians(rot[1]);
                        transform->rotation.z = DirectX::XMConvertToRadians(rot[2]);
                    }
                    
                    float scale[3] = { transform->scale.x, transform->scale.y, transform->scale.z };
                    if (ImGui::DragFloat3("Scale", scale, 0.1f)) {
                        RecordInspectorEdit(*transform);
                        transform->scale.x = scale[0];
                        transform->scale.y = scale[1];
                        transform->scale.z = scale[2];
                    }
                    
                    ImGui::TreePop();
                }
            }
            
            CreateAudioInspector(*world);

            // Tag компонент
            if (auto* tag = world->GetComponent<Tag>(m_selectedEntity)) {
                if (ImGui::TreeNode("Tag")) {
                    char buffer[256];
                    strncpy_s(buffer, tag->name.c_str(), sizeof(buffer) - 1);
                    buffer[sizeof(buffer) - 1] = '\0';
                    
                    if (ImGui::InputText("Name", buffer, sizeof(buffer))) {
                        RecordInspectorEdit(*tag);
                        tag->name = buffer;
                    }
                    
                    ImGui::TreePop();
                }
            }
            
            // MeshRenderer компонент
            if (auto* meshRenderer = world->GetComponent<MeshRenderer>(m_selectedEntity)) {
                if (ImGui::TreeNodeEx("Mesh Renderer", ImGuiTreeNodeFlags_DefaultOpen)) {
                    float color[4] = { 
                        meshRenderer->color.x, 
                        meshRenderer->color.y, 
                        meshRenderer->color.z,
                        meshRenderer->color.w
                    };
                    if (ImGui::ColorEdit4("Color", color)) {
                        RecordInspectorEdit(*meshRenderer);
                        meshRenderer->color.x = color[0];
                        meshRenderer->color.y = color[1];
                        meshRenderer->color.z = color[2];
                        meshRenderer->color.w = color[3];
                    }
                    
                    EditInspectorValue(*meshRenderer, meshRenderer->visible, [](bool& value) { return ImGui::Checkbox("Visible", &value); });
                    
                    // Primitive Type
                    const char* primitiveTypes[] = { "Triangle", "Quad", "Cube" };
                    int currentType = static_cast<int>(meshRenderer->primitiveType);
                    if (ImGui::Combo("Primitive Type", &currentType, primitiveTypes, 3)) {
                        RecordInspectorEdit(*meshRenderer);
                        meshRenderer->primitiveType = static_cast<PrimitiveType>(currentType);
                    }

                    if (auto path = ChooseAsset("Mesh", AssetType::Mesh, meshRenderer->meshAssetPath)) {
                        RecordComponentEdit(*meshRenderer);
                        meshRenderer->meshAssetPath = std::move(*path);
                    }
                    ImGui::BeginDisabled(!CanEditScene());
                    if (auto path = ChooseAsset("Material", AssetType::Material, meshRenderer->materialAssetPath)) {
                        RecordComponentEdit(*meshRenderer);
                        meshRenderer->materialAssetPath = std::move(*path);
                        meshRenderer->instance.reset();
                    }
                    if (CanEditScene() && ImGui::BeginDragDropTarget()) {
                        AcceptObjectDrop(*world, m_selectedEntity);
                        ImGui::EndDragDropTarget();
                    }
                    if (ImGui::Button("Preview")) OpenMaterialPreview(meshRenderer->materialAssetPath, meshRenderer);
                    ImGui::SameLine();
                    EditMaterialParameters(*meshRenderer, meshRenderer->materialAssetPath, meshRenderer->instance, false);
                    EditMaterialLayers(*meshRenderer, false);
                    ImGui::EndDisabled();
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
            
            if (m_scripts || world->HasComponent<ScriptBehaviors>(m_selectedEntity)) CreateScriptInspector(*world);

            // Rigidbody компонент
            if (auto* rigidbody = world->GetComponent<Rigidbody>(m_selectedEntity)) {
                if (ImGui::TreeNode("Rigidbody")) {
                    EditInspectorValue(*rigidbody, rigidbody->mass, [](float& v) { return ImGui::DragFloat("Mass", &v, 0.1f, 0.1f, 100.0f); });
                    EditInspectorValue(*rigidbody, rigidbody->useGravity, [](bool& v) { return ImGui::Checkbox("Use Gravity", &v); });
                    EditInspectorValue(*rigidbody, rigidbody->isKinematic, [](bool& v) { return ImGui::Checkbox("Is Kinematic", &v); });
                    
                    ImGui::Separator();
                    ImGui::Text("Physics Properties:");
                    EditInspectorValue(*rigidbody, rigidbody->drag, [](float& v) { return ImGui::DragFloat("Drag", &v, 0.01f, 0.0f, 1.0f); });
                    EditInspectorValue(*rigidbody, rigidbody->restitution, [](float& v) { return ImGui::DragFloat("Restitution", &v, 0.01f, 0.0f, 1.0f); });
                    
                    ImGui::Separator();
                    ImGui::Text("Runtime Info:");
                    // Показываем скорость только для чтения
                    ImGui::Text("Velocity: (%.2f, %.2f, %.2f)", 
                        rigidbody->velocity.x, rigidbody->velocity.y, rigidbody->velocity.z);
                    
                    EditInspectorValue(*rigidbody, rigidbody->isSleeping, [](bool& v) { return ImGui::Checkbox("Is Sleeping", &v); });
                    EditInspectorValue(*rigidbody, rigidbody->isGrounded, [](bool& v) { return ImGui::Checkbox("Is Grounded", &v); });
                    
                    if (ImGui::Button("Add Impulse Up")) {
                        RecordComponentEdit(*rigidbody);
                        rigidbody->AddImpulse({0.0f, 5.0f, 0.0f});
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Reset Velocity") && !DirectX::XMVector3Equal(
                            DirectX::XMLoadFloat3(&rigidbody->velocity), DirectX::XMVectorZero())) {
                        RecordComponentEdit(*rigidbody);
                        rigidbody->velocity = {0.0f, 0.0f, 0.0f};
                    }
                    
                    ImGui::TreePop();
                }
            }
            
            // Collider компонент
            if (auto* collider = world->GetComponent<Collider>(m_selectedEntity)) {
                if (ImGui::TreeNode("Collider")) {
                    EditInspectorValue(*collider, collider->isTrigger, [](bool& value) { return ImGui::Checkbox("Is Trigger", &value); });
                    
                    // Тип коллайдера
                    const char* colliderTypes[] = { "Box", "Sphere" };
                    int currentType = static_cast<int>(collider->type);
                    if (ImGui::Combo("Collider Type", &currentType, colliderTypes, 2)) {
                        RecordInspectorEdit(*collider);
                        collider->type = static_cast<ColliderType>(currentType);
                    }
                    
                    if (collider->type == ColliderType::Box) {
                        float extents[3] = { collider->halfExtents.x, collider->halfExtents.y, collider->halfExtents.z };
                        if (ImGui::DragFloat3("Half Extents", extents, 0.1f)) {
                            RecordInspectorEdit(*collider);
                            collider->halfExtents.x = extents[0];
                            collider->halfExtents.y = extents[1];
                            collider->halfExtents.z = extents[2];
                        }
                    } else if (collider->type == ColliderType::Sphere) {
                        float radius = collider->halfExtents.x;
                        if (ImGui::DragFloat("Radius", &radius, 0.1f)) {
                            RecordInspectorEdit(*collider);
                            collider->halfExtents.x = radius;
                            collider->halfExtents.y = radius;
                            collider->halfExtents.z = radius;
                        }
                    }
                    
                    float offset[3] = { collider->offset.x, collider->offset.y, collider->offset.z };
                    if (ImGui::DragFloat3("Offset", offset, 0.1f)) {
                        RecordInspectorEdit(*collider);
                        collider->offset.x = offset[0];
                        collider->offset.y = offset[1];
                        collider->offset.z = offset[2];
                    }
                    
                    ImGui::TreePop();
                }
            }
            ImGui::PopID();
        } else {
            ImGui::Text("No entity selected");
        }
    }
    ImGui::End();
}


uint32_t EditorGUI::DrawAudioMarkers(World& world, ImDrawList& draw) {
    using namespace DirectX;
    const auto sources = world.GetEntitiesWith<AudioEmitter, Transform>();
    if (sources.empty()) return NULL_ENTITY;
    const XMFLOAT4X4 matrix(m_renderer->GetViewProjection().data());
    const auto viewProjection = XMLoadFloat4x4(&matrix);
    const auto project = [&](XMVECTOR position, ImVec2& screen) {
        const auto clip = XMVector3Transform(position, viewProjection);
        const float w = XMVectorGetW(clip);
        if (w <= 0 || XMVectorGetZ(clip) < 0 || XMVectorGetZ(clip) > w) return false;
        screen = {m_viewportX + (1 + XMVectorGetX(clip) / w) * m_viewportWidth * 0.5f,
            m_viewportY + (1 - XMVectorGetY(clip) / w) * m_viewportHeight * 0.5f};
        return std::isfinite(screen.x) && std::isfinite(screen.y);
    };
    const auto ring = [&](XMVECTOR center, XMVECTOR x, XMVECTOR y, ImU32 color, float thickness) {
        constexpr int segments = 64;
        for (int i = 0; i <= segments; ++i) {
            const float angle = XM_2PI * i / segments;
            ImVec2 point;
            if (project(center + x * std::cos(angle) + y * std::sin(angle), point)) draw.PathLineTo(point);
            else draw.PathStroke(color, ImDrawFlags_None, thickness);
        }
        draw.PathStroke(color, ImDrawFlags_None, thickness);
    };

    const auto mouse = ImGui::GetIO().MousePos;
    const auto camera = ActiveCamera(world);
    const auto* eye = world.GetComponent<Transform>(camera);
    Entity clicked = NULL_ENTITY;
    for (const auto entity : sources) {
        const auto position = WorldPosition(world, entity);
        const auto origin = XMLoadFloat3(&position);
        const auto& sound = world.GetComponent<AudioEmitter>(entity)->sound;
        const bool selected = m_hasSelectedEntity && entity == m_selectedEntity;
        if (sound.spatial && sound.ValidRadius()) {
            const float radius = sound.radius;
            const auto x = XMVectorSet(radius, 0, 0, 0);
            const auto y = XMVectorSet(0, radius, 0, 0);
            const auto z = XMVectorSet(0, 0, radius, 0);
            const auto wire = IM_COL32(255, 139, 165, selected ? 180 : 75);
            ring(origin, x, y, wire, 1.0f);
            ring(origin, x, z, wire, 1.0f);
            ring(origin, y, z, wire, 1.0f);

            // The silhouette is the circle where rays from the camera are tangent to the sphere.
            if (eye) {
                const auto toEye = XMLoadFloat3(&eye->position) - origin;
                const float distance = XMVectorGetX(XMVector3Length(toEye));
                if (distance > radius) {
                    const auto normal = toEye / distance;
                    const auto axis = XMVector3Normalize(XMVector3Orthogonal(normal));
                    const float offset = radius * radius / distance;
                    const float size = std::sqrt(std::max(0.0f, radius * radius - offset * offset));
                    ring(origin + normal * offset, axis * size, XMVector3Cross(normal, axis) * size,
                        IM_COL32(255, 139, 165, selected ? 255 : 135), selected ? 2.0f : 1.0f);
                }
            }
        }
        ImVec2 center;
        if (world.HasComponent<MeshRenderer>(entity) || !project(origin, center)) continue;
        const float dx = center.x - mouse.x, dy = center.y - mouse.y;
        const bool hovered = m_viewportHovered && dx * dx + dy * dy <= 144;
        if (hovered && m_viewportFocused) clicked = entity;
        const auto color = hovered || selected ? IM_COL32(255, 255, 255, 255)
            : assetStyles[static_cast<size_t>(AssetType::Audio)].color;
        draw.AddCircleFilled(center, 12, IM_COL32(15, 23, 33, 236));
        draw.AddCircle(center, 12, color);
        draw.AddRectFilled({center.x - 7, center.y - 3}, {center.x - 3, center.y + 3}, color);
        draw.AddTriangleFilled({center.x - 5, center.y}, {center.x + 1, center.y - 6}, {center.x + 1, center.y + 6}, color);
        draw.PathArcTo(center, 6, -0.8f, 0.8f, 8);
        draw.PathStroke(color, 0, 1.5f);
    }
    return clicked;
}

void EditorGUI::CreateViewport(World* world) {
    if (!HasViewportRect()) {
        return;
    }

    ImVec2 viewportPos(m_viewportX, m_viewportY);
    ImVec2 viewportSize(m_viewportWidth, m_viewportHeight);
    ImVec2 viewportEnd(viewportPos.x + viewportSize.x, viewportPos.y + viewportSize.y);
    ImVec2 mousePos = ImGui::GetIO().MousePos;

    const auto* hovered = ImGui::GetCurrentContext()->HoveredWindow;
    const auto* workspace = ImGui::FindWindowByName("##StudioWorkspace");
    m_viewportHovered = mousePos.x >= viewportPos.x && mousePos.x < viewportEnd.x &&
                        mousePos.y >= viewportPos.y && mousePos.y < viewportEnd.y &&
                        (!hovered || hovered->RootWindow == workspace) &&
                        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    m_viewportFocused = m_viewportHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left);

    ImDrawList* drawList = ImGui::GetBackgroundDrawList(ImGui::GetMainViewport());
    drawList->PushClipRect(viewportPos, viewportEnd, true);
    const auto audioHit = !m_isPlayMode && world && m_audio ? DrawAudioMarkers(*world, *drawList) : NULL_ENTITY;
    const ImU32 borderColor = m_viewportFocused ? IM_COL32(226, 154, 66, 255) : IM_COL32(48, 62, 77, 255);
    drawList->AddRect(viewportPos, viewportEnd, borderColor, 0.0f, 0, 1.0f);
    const char* mode = m_isPlayMode ? "PLAY  /  Game view" : "PERSPECTIVE  /  LIT";
    const auto titleSize = ImGui::CalcTextSize(mode);
    const ImVec2 title(viewportPos.x + 17, viewportPos.y + 16);
    drawList->AddRectFilled(ImVec2(title.x - 7, title.y - 5),
        ImVec2(title.x + titleSize.x + 8, title.y + titleSize.y + 5), IM_COL32(15, 23, 33, 236), 4);
    drawList->AddText(title, m_isPlayMode ? IM_COL32(122, 231, 205, 255) : IM_COL32(245, 180, 95, 255), mode);
    if (m_scripts && !m_scripts->GameStatus().empty()) {
        const char* text = m_scripts->GameStatus().c_str();
        const float wrap = std::max(20.0f, viewportSize.x - 44.0f);
        const auto size = ImGui::CalcTextSize(text, nullptr, false, wrap);
        const ImVec2 origin(viewportPos.x + 17, viewportEnd.y - size.y - 19);
        drawList->AddRectFilled(ImVec2(origin.x - 7, origin.y - 5),
            ImVec2(origin.x + size.x + 8, origin.y + size.y + 5), IM_COL32(15, 23, 33, 236), 4);
        drawList->AddText(nullptr, 0, origin, IM_COL32(234, 243, 250, 255), text, nullptr, wrap);
    } else if (!m_isPlayMode) {
        drawList->AddText(ImVec2(viewportPos.x + 16, viewportEnd.y - 24), IM_COL32(154, 169, 185, 255),
            "LMB  Select     RMB + WASD  Navigate     F  Frame selection");
    }
    drawList->PopClipRect();

    if (m_isPlayMode || !world) return;
    const float u = (mousePos.x - viewportPos.x) / viewportSize.x;
    const float v = (mousePos.y - viewportPos.y) / viewportSize.y;
    const auto* payload = ImGui::GetDragDropPayload();
    if (payload && m_viewportHovered && m_renderSystem && CanEditScene()) {
        const bool placingMesh = payload->IsDataType(MeshAssetPayload);
        const bool placingAudio = payload->IsDataType(AudioAssetPayload);
        const auto hit = m_renderSystem->TraceViewport(*world, u, v);
        if (hit && (placingMesh || placingAudio || hit->entity != NULL_ENTITY)) {
            const ImRect target(viewportPos, viewportEnd);
            if (ImGui::BeginDragDropTargetViewport(ImGui::GetMainViewport(), &target)) {
                if (placingMesh || placingAudio) {
                    if (auto path = DroppedAsset(placingMesh ? MeshAssetPayload : AudioAssetPayload))
                        PlaceAsset(*world, placingMesh ? AssetType::Mesh : AssetType::Audio, *path, hit->position);
                } else AcceptObjectDrop(*world, hit->entity);
                ImGui::EndDragDropTarget();
            }
        }
    }
    const bool gizmoOwnsMouse = !payload && m_hasSelectedEntity && DrawGizmo(world, m_selectedEntity);
    if (m_viewportFocused && !gizmoOwnsMouse && m_renderSystem && !ImGui::IsAnyItemActive() &&
        !ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
        if (audioHit != NULL_ENTITY) {
            m_selectedEntity = audioHit;
            m_hasSelectedEntity = true;
        } else if (const auto hit = m_renderSystem->Pick(*world, u, v)) {
            m_selectedEntity = *hit;
            m_hasSelectedEntity = *hit != NULL_ENTITY;
        }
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



void EditorGUI::CreateAssetBrowser(World* world) {
    if (ImGui::Begin("Content Browser", &m_showAssetBrowser)) {
        static char search[128]{};
        static AssetType kind = AssetType::Mesh;
        static std::string selection;
        for (size_t i = 0; i < IM_ARRAYSIZE(assetStyles); ++i) {
            const auto type = static_cast<AssetType>(i);
            if (ImGui::RadioButton(assetStyles[i].filter, kind == type)) kind = type;
            ImGui::SameLine();
        }
        if (ImGui::GetContentRegionAvail().x < 240) ImGui::NewLine();
        ImGui::SetNextItemWidth(168.0f);
        ImGui::InputTextWithHint("##AssetsSearch", "Search assets", search, sizeof(search));
        ImGui::SameLine();
        auto& catalog = ResourceCatalog::GetInstance();
        if (ImGui::Button("Rescan")) catalog.Refresh();
        ImGui::SameLine();
        ImGui::TextDisabled("%zu assets", catalog.GetAssetCount());

        ImGuiTextFilter filter(search);
        std::vector<const AssetInfo*> assets;
        for (const auto& asset : catalog.GetAssets()) {
            if ((kind == AssetType::Other || kind == asset.type) && filter.PassFilter(asset.name.c_str())) assets.push_back(&asset);
        }
        const size_t itemCount = assets.size();
        const int columns = std::clamp(static_cast<int>(ImGui::GetContentRegionAvail().x / 142.0f), 1, 12);
        if (itemCount == 0) ImGui::TextDisabled("%s", catalog.IsRefreshing() ? "Indexing project assets..." : "No matching assets");
        else if (ImGui::BeginTable("##BrowserGrid", columns, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_ScrollY)) {
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>((itemCount + columns - 1) / columns));
            while (clipper.Step()) for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                ImGui::TableNextRow();
                for (int col = 0; col < columns; ++col) {
                    const size_t index = static_cast<size_t>(row * columns + col);
                    if (index >= itemCount) break;
                    ImGui::TableNextColumn();
                    const auto& asset = *assets[index];
                    ImGui::PushID(asset.path.c_str());
                    const bool clicked = DrawAssetCard(asset, selection == asset.path);
                    if (clicked) selection = asset.path;
                    if (asset.type == AssetType::Material) {
                        HandleMaterialAsset(asset, clicked);
                    } else if (asset.type == AssetType::Mesh || asset.type == AssetType::Audio) {
                        HandlePlaceableAsset(*world, asset, clicked);
                    } else if (asset.type == AssetType::Texture) {
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                            ImGui::SetTooltip("%s\nDrag onto an object or texture slot. Shift + drag adds a layer.",
                                asset.path.c_str());
                        }
                        if (DoubleClick(clicked) && m_hasSelectedEntity && CanEditScene()) {
                            if (auto* mesh = world->GetComponent<MeshRenderer>(m_selectedEntity)) {
                                RecordComponentEdit(*mesh);
                                SetBaseTexture(*mesh, asset.path);
                            }
                        }
                        if (m_labInteractive) DragAsset(asset, TextureAssetPayload);
                    } else if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                        ImGui::SetTooltip("%s", asset.path.c_str());
                    }
                    ImGui::PopID();
                }
            }
            ImGui::EndTable();
        }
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


void EditorGUI::CreateToolbar(World* world) {
    if (ImGui::Begin("Toolbar", nullptr, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(Amber, "AID STUDIO");
        ImGui::SameLine(0, 16);
        ImGui::TextUnformatted(m_sceneName.c_str());
        ImGui::SameLine(0, 14);
        ImGui::TextDisabled("|");
        ImGui::SameLine(0, 14);
        const bool loading = !m_sceneLoad.IsComplete() || bool(m_buildWorld) || !m_meshDrops.empty();
        if (!m_meshDrops.empty()) {
            ImGui::TextDisabled("Loading mesh...");
            ImGui::SameLine();
        }
        ImGui::BeginDisabled(!m_isPlayMode && (loading || (m_scripts && m_scripts->IsReloading())));
        ImGui::PushStyleColor(ImGuiCol_Button, m_isPlayMode ? ImVec4(0.55f, 0.23f, 0.20f, 1) : ImVec4(0.63f, 0.37f, 0.12f, 1));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, m_isPlayMode ? ImVec4(0.71f, 0.29f, 0.23f, 1) : ImVec4(0.77f, 0.46f, 0.16f, 1));
        if (ImGui::Button(m_isPlayMode ? "Stop  [Esc]" : "Play", ImVec2(88, 0))) {
            if (m_isPlayMode) StopPlay();
            else if (!m_scripts || m_scripts->Start(*world)) {
                m_isPlayMode = true;
                if (m_audio && !world->GetEntitiesWith<AudioEmitter>().empty()) StartAudio();
                LOG_INFO("Switched to Play mode");
            }
        }
        ImGui::PopStyleColor(2);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(m_isPlayMode || loading || !m_scripts);
        if (ImGui::Button("Open Demo")) OpenShowcase(world);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(m_isPlayMode || loading);
        if (ImGui::Button("Save")) SaveScene(world, "saved_scene.json");
        ImGui::EndDisabled();

        const float toolsWidth = 300.0f;
        if (ImGui::GetContentRegionAvail().x > toolsWidth) {
            ImGui::SameLine(0, 18);
            ImGui::BeginDisabled(m_isPlayMode);
            for (const auto& [operation, label] : {std::pair{GizmoOperation::Translate, "Move"},
                {GizmoOperation::Rotate, "Rotate"}, {GizmoOperation::Scale, "Scale"}}) {
                const bool active = m_gizmoOperation == operation;
                if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.29f, 0.24f, 0.17f, 1));
                if (ImGui::Button(label)) m_gizmoOperation = operation;
                if (active) ImGui::PopStyleColor();
                ImGui::SameLine();
            }
            if (ImGui::Button(m_gizmoMode == GizmoMode::Local ? "Local" : "World")) {
                m_gizmoMode = m_gizmoMode == GizmoMode::Local ? GizmoMode::World : GizmoMode::Local;
            }
            ImGui::SameLine();
            ImGui::Checkbox("Snap", &m_useSnap);
            if (m_useSnap) {
                ImGui::SameLine();
                ImGui::SetNextItemWidth(52.0f);
                const int axis = static_cast<int>(m_gizmoOperation);
                ImGui::DragFloat("##GridSnap", &m_snapValues[axis], 0.05f, 0.05f, 90.0f, "%.2f");
            }
            ImGui::EndDisabled();
        }
        const auto value = m_fps > 0.0f ? std::to_string(static_cast<int>(m_fps)) + " FPS" : std::string{};
        if (ImGui::GetContentRegionAvail().x > ImGui::CalcTextSize(value.c_str()).x + 25) {
            const float edge = ImGui::GetWindowContentRegionMax().x;
            ImGui::SameLine(edge - ImGui::CalcTextSize(value.c_str()).x);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(Muted, "%s", value.c_str());
        }
    }
    ImGui::End();
}

void EditorGUI::HandleGizmo(World* world) {
    if (m_isPlayMode || ImGui::GetIO().WantTextInput || ImGui::IsMouseDown(ImGuiMouseButton_Right)) return;
    if (ImGui::IsKeyPressed(ImGuiKey_F) && HasViewportRect()) FrameSelection(world);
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

bool EditorGUI::CanEditScene() const {
    return m_labInteractive && !m_isPlayMode && m_sceneLoad.IsComplete() && !m_buildWorld;
}

void EditorGUI::HandleEditShortcuts(World* world) {
    const auto& io = ImGui::GetIO();
    if (!CanEditScene() || io.AppFocusLost || io.WantTextInput || ImGui::IsAnyItemActive() ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) || ImGuizmo::IsUsing() ||
        ImGui::IsMouseDown(ImGuiMouseButton_Right)) return;

    if (io.KeyMods == 0 && ImGui::IsKeyPressed(ImGuiKey_Delete, false)) DeleteSelection(world);
    else if (io.KeyMods == ImGuiMod_Ctrl && ImGui::IsKeyPressed(ImGuiKey_Z, false)) UndoEdit(world);
    else if ((io.KeyMods == ImGuiMod_Ctrl && ImGui::IsKeyPressed(ImGuiKey_Y, false)) ||
             (io.KeyMods == (ImGuiMod_Ctrl | ImGuiMod_Shift) && ImGui::IsKeyPressed(ImGuiKey_Z, false))) RedoEdit(world);
}

void EditorGUI::ClearEditHistory() {
    m_meshDrops.clear();
    m_editHistory.clear();
    m_editCursor = 0;
    m_editControl = 0;
    m_gizmoEditEntity = NULL_ENTITY;
}

void EditorGUI::RecordEdit(SceneEdit edit) {
    m_editHistory.resize(m_editCursor);
    if (m_editHistory.size() == EditHistoryLimit) m_editHistory.erase(m_editHistory.begin());
    m_editHistory.push_back(std::move(edit));
    m_editCursor = m_editHistory.size();
    m_editControl = 0;
}

void EditorGUI::RecordEntityEdit(World& world, uint32_t entity, bool remove) {
    SceneEdit edit{entity, [entity, removed = std::optional<World::RemovedEntity>{}](World& target) mutable {
        if (removed) {
            target.RestoreEntity(*removed);
            removed.reset();
        } else {
            removed.emplace(target.ExtractEntity(entity));
        }
    }};
    if (remove) edit.toggle(world);
    RecordEdit(std::move(edit));
    if (m_renderSystem) m_renderSystem->InvalidateView();
}

void EditorGUI::DeleteSelection(World* world) {
    if (!CanEditScene() || !m_hasSelectedEntity) return;
    if (world->IsEntityValid(m_selectedEntity)) RecordEntityEdit(*world, m_selectedEntity, true);
    ClearSelection();
}

void EditorGUI::ApplyEdit(World* world, size_t index) {
    auto& edit = m_editHistory[index];
    edit.toggle(*world);
    m_editControl = 0;
    m_gizmoEditEntity = NULL_ENTITY;
    if (world->IsEntityValid(edit.entity)) {
        m_selectedEntity = edit.entity;
        m_hasSelectedEntity = true;
    } else if (m_selectedEntity == edit.entity) {
        ClearSelection();
    }
    if (m_renderSystem) m_renderSystem->InvalidateView();
}

void EditorGUI::UndoEdit(World* world) {
    if (!CanEditScene() || m_editCursor == 0) return;
    ApplyEdit(world, m_editCursor - 1);
    --m_editCursor;
}

void EditorGUI::RedoEdit(World* world) {
    if (!CanEditScene() || m_editCursor == m_editHistory.size()) return;
    ApplyEdit(world, m_editCursor);
    ++m_editCursor;
}

void EditorGUI::FrameSelection(World* world) {
    if (!m_hasSelectedEntity) return;
    const auto* target = world->GetComponent<Transform>(m_selectedEntity);
    if (!target) return;
    using namespace DirectX;
    const XMMATRIX model = target->GetMatrix() * ParentMatrix(*world, m_selectedEntity);
    MeshBounds bounds{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}};
    if (const auto* mesh = world->GetComponent<MeshRenderer>(m_selectedEntity);
        mesh && mesh->meshResource && mesh->meshResource->bounds) {
        bounds = *mesh->meshResource->bounds;
    }
    const XMFLOAT3 localMin(bounds.minimum.data());
    const XMFLOAT3 localMax(bounds.maximum.data());
    const XMVECTOR minimum = XMLoadFloat3(&localMin);
    const XMVECTOR maximum = XMLoadFloat3(&localMax);
    const XMVECTOR center = XMVector3TransformCoord((minimum + maximum) * 0.5f, model);
    const XMVECTOR half = (maximum - minimum) * 0.5f;
    const XMVECTOR extent = XMVectorAbs(model.r[0]) * XMVectorGetX(half) +
        XMVectorAbs(model.r[1]) * XMVectorGetY(half) + XMVectorAbs(model.r[2]) * XMVectorGetZ(half);
    const float radius = XMVectorGetX(XMVector3Length(extent));
    const auto cameraId = ActiveCamera(*world);
    if (cameraId == NULL_ENTITY || cameraId == m_selectedEntity) return;
    const auto* camera = world->GetComponent<Camera>(cameraId);
    const float tangent = std::tan(camera->fov * 0.5f) * std::min(1.0f, GetViewportAspectRatio());
    const float distance = std::max(2.4f, radius * 1.18f / std::sin(std::atan(tangent)));
    XMStoreFloat3(&world->GetComponent<Transform>(cameraId)->position,
        XMVectorSubtract(center, XMVectorScale(camera->GetForward(), distance)));
}

void EditorGUI::StopPlay() {
    if (!m_isPlayMode) return;
    if (m_audio && m_audio->Active()) m_audio->Stop();
    if (m_scripts) m_scripts->Stop();
    ClearSelection();
    m_isPlayMode = false;
    LOG_INFO("Switched to Edit mode");
}

bool EditorGUI::DrawGizmo(World* world, uint32_t entity) {
    if (!world || !m_hasSelectedEntity || !world->IsEntityValid(entity) || !HasViewportRect()) {
        return false;
    }

    auto* transform = world->GetComponent<Transform>(entity);
    if (!transform) {
        return false;
    }

    const auto cameraEntity = ActiveCamera(*world);
    if (cameraEntity == NULL_ENTITY) return false;
    const auto* camera = world->GetComponent<Camera>(cameraEntity);
    const auto* cameraTransform = world->GetComponent<Transform>(cameraEntity);

    using namespace DirectX;
    XMVECTOR eye = XMLoadFloat3(&cameraTransform->position);
    XMVECTOR at = XMVectorAdd(eye, camera->GetForward());
    XMMATRIX viewMatrix = XMMatrixLookAtLH(eye, at, camera->GetUp());
    XMMATRIX projectionMatrix = XMMatrixPerspectiveFovLH(camera->fov, GetViewportAspectRatio(), camera->nearPlane, camera->farPlane);
    const auto parent = ParentMatrix(*world, entity);
    XMVECTOR determinant;
    const auto parentInverse = XMMatrixInverse(&determinant, parent);
    const float det = XMVectorGetX(determinant);
    if (!std::isfinite(det) || std::abs(det) < 1.0e-8f) return false;
    XMMATRIX objectMatrix = transform->GetMatrix() * parent;
    auto* emitter = world->GetComponent<AudioEmitter>(entity);
    const bool scaleRadius = m_gizmoOperation == GizmoOperation::Scale && emitter &&
        emitter->sound.spatial && !world->HasComponent<MeshRenderer>(entity);
    if (scaleRadius) {
        if (m_gizmoEditEntity != entity) m_gizmoStartRadius = emitter->sound.radius;
        objectMatrix = XMMatrixScaling(m_gizmoStartRadius, m_gizmoStartRadius, m_gizmoStartRadius) *
            XMMatrixTranslationFromVector(objectMatrix.r[3]);
    }

    XMFLOAT4X4 view;
    XMFLOAT4X4 projection;
    XMFLOAT4X4 object;
    XMStoreFloat4x4(&view, viewMatrix);
    XMStoreFloat4x4(&projection, projectionMatrix);
    XMStoreFloat4x4(&object, objectMatrix);

    ImGuizmo::SetOrthographic(false);
    auto* draw = ImGui::GetBackgroundDrawList(ImGui::GetMainViewport());
    draw->PushClipRect(ImVec2(m_viewportX, m_viewportY), ImVec2(m_viewportX + m_viewportWidth, m_viewportY + m_viewportHeight), true);
    ImGuizmo::SetDrawlist(draw);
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
        if (!scaleRadius) XMStoreFloat4x4(&object, XMLoadFloat4x4(&object) * parentInverse);
        float translation[3];
        float rotationDegrees[3];
        float scale[3];
        ImGuizmo::DecomposeMatrixToComponents(reinterpret_cast<float*>(&object), translation, rotationDegrees, scale);

        if (scaleRadius) {
            // A drag on any scale axis resizes the sphere uniformly, in world units.
            const auto changed = std::max_element(std::begin(scale), std::end(scale), [&](float a, float b) {
                return std::abs(a - m_gizmoStartRadius) < std::abs(b - m_gizmoStartRadius);
            });
            if (std::isfinite(*changed) && CanEditScene()) {
                if (m_gizmoEditEntity != entity) RecordComponentEdit(*emitter);
                m_gizmoEditEntity = entity;
                emitter->sound.radius = std::clamp(*changed, AudioSource::MinRadius, AudioSource::MaxRadius);
            }
        } else {
            if (m_gizmoEditEntity != entity && CanEditScene()) {
                RecordComponentEdit(*transform);
                m_gizmoEditEntity = entity;
            }
            transform->position = XMFLOAT3(translation[0], translation[1], translation[2]);
            transform->rotation = XMFLOAT3(
                XMConvertToRadians(rotationDegrees[0]),
                XMConvertToRadians(rotationDegrees[1]),
                XMConvertToRadians(rotationDegrees[2]));
            transform->scale = XMFLOAT3(scale[0], scale[1], scale[2]);
        }
    }
    draw->PopClipRect();
    return ImGuizmo::IsOver() || ImGuizmo::IsUsing();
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

    RecordEntityEdit(*world, entity, false);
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
    const auto quoted = nlohmann::json(value).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    return quoted.substr(1, quoted.size() - 2);
}


void EditorGUI::SaveScene(World* world, const char* path) {
    if (!world || !path) {
        return;
    }

    std::ostringstream file;
    file << "{\n  \"scene\": \"" << EscapeJsonString(m_sceneName) << "\",\n  \"entities\": [\n";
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
        if (const auto* emitter = world->GetComponent<AudioEmitter>(entity)) {
            const auto& sound = emitter->sound;
            const char* action = emitter->action == AudioEmitter::Action::Pulse ? "pulse" :
                emitter->action == AudioEmitter::Action::Gate ? "gate" : "start";
            const nlohmann::json data = {{"path", sound.path}, {"action", action},
                {"bus", sound.bus == AudioBus::Ambience ? "ambience" : "sfx"},
                {"streaming", sound.streaming}, {"loop", sound.loop}, {"spatial", sound.spatial},
                {"gain", sound.gain}, {"priority", sound.priority}, {"radius", sound.radius}};
            file << ",\n      \"audio\": " << data.dump();
        }
        if (world->GetComponent<AudioGate>(entity)) file << ",\n      \"audioGate\": true";
        if (auto* mesh = world->GetComponent<MeshRenderer>(entity)) {
            file << ",\n      \"meshRenderer\": { \"primitiveType\": " << static_cast<int>(mesh->primitiveType)
                 << ", \"visible\": " << (mesh->visible ? "true" : "false")
                 << ", \"meshAssetPath\": \"" << EscapeJsonString(mesh->meshAssetPath) << "\""
                 << ", \"textureAssetPath\": \"" << EscapeJsonString(mesh->textureAssetPath) << "\""
                 << ", \"materialAssetPath\": \"" << EscapeJsonString(mesh->materialAssetPath) << "\""
                 << ", \"shaderAssetPath\": \"" << EscapeJsonString(mesh->shaderAssetPath) << "\""
                 << ", \"color\": ";
            WriteVec4(file, mesh->color);
            if (mesh->instance) {
                file << ", \"instance\": " << WriteMaterialOverrides(*mesh->instance).dump();
            }
            if (!mesh->layers.empty()) {
                auto layers = nlohmann::json::array();
                for (const auto& layer : mesh->layers) {
                    nlohmann::json data = {{"materialAssetPath", layer.materialAssetPath}, {"opacity", layer.opacity}};
                    if (layer.instance) data["instance"] = WriteMaterialOverrides(*layer.instance);
                    layers.push_back(std::move(data));
                }
                file << ", \"layers\": " << layers.dump();
            }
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
        if (const auto* bindings = world->GetComponent<ScriptBehaviors>(entity); bindings && !bindings->empty()) {
            auto scripts = nlohmann::json::array();
            for (const auto& script : *bindings) {
                auto fields = nlohmann::json::object();
                for (const auto& [name, value] : script.fields) {
                    std::visit([&](const auto& field) { fields[name] = field; }, value);
                }
                scripts.push_back({{"file", script.file}, {"class", script.className}, {"fields", std::move(fields)}});
            }
            const bool single = scripts.size() == 1;
            file << (single ? ",\n      \"script\": " : ",\n      \"scripts\": ")
                << (single ? scripts.front() : scripts).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        }

        file << "\n    }";
    }
    file << "\n  ]\n}\n";
    const auto payload = file.str();
    if (!nlohmann::json::accept(payload)) {
        LOG_ERROR(std::string("Scene has invalid values, save cancelled: ") + path);
        return;
    }
    const auto destination = std::filesystem::u8path(path);
    auto temporary = destination;
    temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L".aid.tmp";
    std::ofstream output(temporary, std::ios::binary);
    output << payload;
    output.close();
    if (!output || !MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code error;
        std::filesystem::remove(temporary, error);
        LOG_ERROR(std::string("Could not replace the saved scene: ") + path);
        return;
    }
    LOG_INFO(std::string("Scene saved to ") + path);
}

void EditorGUI::NewScene(World* world) {
    if (!world) {
        return;
    }

    CancelBackgroundWork();
    ClearEditHistory();
    m_sceneName = "Untitled";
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
    m_meshDrops.clear();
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

void EditorGUI::OpenShowcase(World* world) {
    if (!m_scripts || m_isPlayMode) return;
    const auto path = (m_scripts->AssetRoot() / "trap-room.json").u8string();
    LoadScene(world, path.c_str());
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
        const Entity entity = CreateSceneEntity(*m_buildWorld, source);
        m_sceneIds.emplace(source.id, entity);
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
    m_sceneName = m_sceneDocument->name;
    if (m_audio && std::any_of(entities.begin(), entities.end(), [](const auto& e) { return e.emitter.has_value(); }))
        ImGui::SetWindowFocus("Lab 4 - Audio");
    world->SwapScene(*m_buildWorld);
    ClearEditHistory();
    ClearSelection();
    for (Entity entity : world->GetEntitiesWith<ScriptBehaviors>()) {
        const auto* tag = world->GetComponent<Tag>(entity);
        if (tag && tag->name == "Player") {
            m_selectedEntity = entity;
            m_hasSelectedEntity = true;
            break;
        }
    }
    RetireScene(std::move(m_buildWorld)); m_sceneDocument.reset(); m_sceneIds.clear();
    LOG_INFO("Scene finalized on main thread");
}

void EditorGUI::StartAudio() {
    m_audioError.clear();
    if (m_audio->engine.Ready()) return;
    try {
        m_audio->engine.Initialize(CreateAudioOutput());
    } catch (const std::exception& e) {
        m_audioError = e.what();
        LOG_ERROR(m_audioError);
    }
}

void EditorGUI::CreateAudioPanel(World& world) {
    if (ImGui::Begin("Lab 4 - Audio")) {
        auto& engine = m_audio->engine;
        const auto& stats = engine.Stats();
        const bool wide = ImGui::GetContentRegionAvail().x >= 960.f;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8, 4));
        ImGui::BeginGroup();
        if (!m_audio->Active()) {
            ImGui::TextDisabled("Content Browser > Audio: drag a WAV into the scene, then Play");
            ImGui::TextDisabled("File > Open Audio Demo");
        } else if (m_audio->Beacon()) {
            ImGui::Text("Arrows: move beacon | Space: pulse | G: gate %s", m_audio->GateOpen() ? "open" : "closed");
            ImGui::TextDisabled("Hold RMB in viewport + WASD to move listener");
        } else {
            ImGui::Text("Audio emitters: %zu", world.GetEntitiesWith<AudioEmitter>().size());
            ImGui::TextDisabled("Hold RMB in viewport + WASD to move listener");
        }
        ImGui::Text("Voices: %zu / %zu | Clips: %zu | Streams: %zu | Jobs: %zu",
            stats.voices, AudioEngine::VoiceLimit, stats.clips, stats.streams, stats.pending);
        ImGui::Text("Mix: %.3f ms/block | Peak: %.2f | Blocked: %zu | Duck: %.2f",
            stats.mixMs, stats.peak, stats.blocked, stats.duckGain);
        ImGui::Text("Stream: %.1f s | Buffered: %zu frames | Underruns: %zu | Output gaps: %zu",
            stats.streamSeconds, stats.bufferedFrames, stats.underruns, stats.outputStarvations);
        ImGui::Text("Rejected: %zu | Replaced: %zu", stats.rejected, stats.stolen);
        ImGui::EndGroup();
        if (wide) ImGui::SameLine(0, 32);
        ImGui::BeginGroup();
        for (auto bus : {AudioBus::Ambience, AudioBus::Sfx}) {
            float volume = engine.Volume(bus);
            ImGui::SetNextItemWidth(160);
            if (ImGui::SliderFloat(bus == AudioBus::Ambience ? "Ambience" : "SFX", &volume, 0, 1, "%.2f",
                ImGuiSliderFlags_AlwaysClamp)) engine.SetVolume(bus, volume);
            if (bus == AudioBus::Ambience) ImGui::SameLine();
        }
        ImGui::Checkbox("Low pass", &m_lowPass);
        ImGui::SameLine();
        ImGui::Checkbox("Echo", &m_echo);
        ImGui::SameLine();
        ImGui::Checkbox("Ducking", &m_ducking);
        ImGui::SameLine();
        ImGui::Checkbox("Occlusion", &m_occlusion);
        engine.SetEffects(m_lowPass, m_echo, m_ducking, m_occlusion);
        if (m_audio->Active()) {
            if (ImGui::Button("Restart audio")) {
                m_audio->Stop();
                StartAudio();
            }
            if (m_audio->Beacon()) {
                ImGui::SameLine();
                if (ImGui::Button("Stop beacon")) engine.StopOwner(m_audio->Beacon());
                ImGui::SameLine();
                if (ImGui::Button("Stress voices")) m_audio->Stress(world);
                ImGui::SameLine();
                if (ImGui::Button("Remove beacon")) m_audio->RemoveBeacon(world);
            }
        }
        const auto& error = m_audioError.empty() ? engine.Error() : m_audioError;
        if (!error.empty()) ImGui::TextWrapped("%s", error.c_str());
        ImGui::EndGroup();
        ImGui::PopStyleVar();
    }
    ImGui::End();
}

void EditorGUI::CreateMaterialPanel() {
    if (!m_renderSystem) return;
    if (ImGui::Begin("Lab 3 - Materials")) {
        ImGui::Text("PSOs: %zu | Switches: %zu | Objects: %d", m_renderer->PipelineCount(),
            m_renderer->PipelineSwitches(), m_renderSystem->GetLastRenderedCount());
        ImGui::Checkbox("Frustum culling", &m_renderSystem->culling);
        ImGui::SameLine();
        ImGui::Checkbox("Instancing", &m_renderSystem->instancing);
        ImGui::Checkbox("Parallel recording (512+ objects)", &m_renderSystem->parallelRecording);
        ImGui::Text("Culled: %zu | Draw calls: %zu", m_renderSystem->culled, m_renderSystem->drawCalls);
        if (ImGui::Button("Refresh materials")) {
            m_renderSystem->RefreshMaterials();
            ResourceCatalog::GetInstance().Refresh();
        }
        ImGui::TextWrapped("Double-click a material to preview it. Drag it onto a mesh or another material.");
    }
    ImGui::End();
}

void EditorGUI::CreateJobPanel() {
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
        ImGui::BeginDisabled(m_isPlayMode);
        if (ImGui::Button("Create 12000-object scene") && m_createScene) { CancelBackgroundWork(); m_createScene(12000); }
        if (ImGui::Button("Load model/texture batch") && m_loadDemo) m_loadDemo();
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        ImGui::TextWrapped("Pink cubes are placeholders. GPU resources appear after their upload fence. Resource status and errors are shown in the Inspector.");
    }
    ImGui::End();
}

void EditorGUI::CreateScriptPanel(World* world) {
    if (!m_scripts) return;
    if (ImGui::Begin("Lab 2 - Scripting")) {
        ImGui::BeginDisabled(m_isPlayMode || !m_sceneLoad.IsComplete() || bool(m_buildWorld));
        if (ImGui::Button("Open Relay Station")) OpenShowcase(world);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(m_scripts->IsReloading());
        if (ImGui::Button("Reload scripts")) m_scripts->RequestReload();
        ImGui::EndDisabled();
        ImGui::TextWrapped("Watching %s", (m_scripts->AssetRoot() / "scripts").u8string().c_str());
        ImGui::TextWrapped("%s", m_scripts->ReloadStatus().c_str());
        if (!m_scripts->GameStatus().empty()) ImGui::TextWrapped("%s", m_scripts->GameStatus().c_str());
    }
    ImGui::End();
}
