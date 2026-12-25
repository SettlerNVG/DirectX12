#pragma once

#include <memory>
#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <functional>
#include <unordered_map>
#include "../Components/MeshRenderer.h"
#include "../Jobs/JobSystem.h"
#include "../Resources/ResourceManager.h"
#include "../Resources/SceneLoader.h"

// Forward declarations
class World;
class RenderAdapter;
class RenderSystem;
class ScriptSystem;
enum class AssetType;
struct AssetInfo;
struct ImDrawList;
struct ImGuiTextFilter;
struct ImGui_ImplDX12_InitInfo;

// Главный класс редактора ImGui
class EditorGUI {
public:
    EditorGUI();
    ~EditorGUI();
    
    // Инициализация ImGui
    bool Initialize(HWND hwnd, RenderAdapter* renderer);
    
    // Завершение работы
    void Shutdown();
    
    // Обновление интерфейса (вызывается каждый кадр)
    void Update(World* world, float deltaTime);
    
    // Рендеринг интерфейса
    void Render();
    
    // Проверка, захватывает ли ImGui ввод
    bool WantCaptureMouse() const;
    bool WantCaptureKeyboard() const;
    
    // Режимы редактора
    bool IsPlayMode() const { return m_isPlayMode; }
    void StopPlay();
    void SetAudio(AudioScene& audio) { m_audio = &audio; }
    void SetScripting(ScriptSystem& scripts) { m_scripts = &scripts; }
    bool HasViewportRect() const { return m_viewportWidth > 1.0f && m_viewportHeight > 1.0f; }
    bool IsViewportHovered() const { return m_viewportHovered; }
    float GetViewportX() const { return m_viewportRenderX; }
    float GetViewportY() const { return m_viewportRenderY; }
    float GetViewportWidth() const { return m_viewportWidth; }
    float GetViewportHeight() const { return m_viewportHeight; }
    float GetViewportAspectRatio() const { return HasViewportRect() ? (m_viewportWidth / m_viewportHeight) : (800.0f / 600.0f); }
    void SetRuntimeStats(int renderedObjects, int activeCollisions);
    void SetLabServices(JobSystem* jobs, ResourceManager* resources, RenderSystem* renderSystem, bool interactive);
    void SetDemoActions(std::function<void()> load, std::function<void(size_t)> scene) { m_loadDemo = std::move(load); m_createScene = std::move(scene); }
    void ClearSelection() { m_hasSelectedEntity = false; m_selectedEntity = 0; }
    void ClearEditHistory();
    void CancelBackgroundWork();
    void OpenShowcase(World* world);
    
    // Gizmo операции
    enum class GizmoOperation {
        Translate,
        Rotate,
        Scale
    };
    
    enum class GizmoMode {
        Local,
        World
    };

private:
    // Создание главного меню
    void CreateMainMenuBar(World* world);
    
    // Создание dockspace
    void CreateDockSpace();
    
    // Создание панелей
    void CreateSceneHierarchy(World* world);
    void CreateScriptAssets(const ImGuiTextFilter& filter);
    void HandleMaterialAsset(const AssetInfo& asset, bool clicked);
    void HandlePlaceableAsset(World& world, const AssetInfo& asset, bool clicked);
    void PlaceAsset(World& world, AssetType type, const std::string& path, const DirectX::XMFLOAT3& position);
    void AcceptObjectDrop(World& world, uint32_t entity);
    void PumpMeshDrops(World& world);
    void ChangeEmitter(World& world, uint32_t entity, std::optional<AudioEmitter> emitter);
    void CreateAudioInspector(World& world);
    uint32_t DrawAudioMarkers(World& world, ImDrawList& draw);
    void OpenMaterialPreview(const std::string& path, const MeshRenderer* source = nullptr);
    bool CreateMaterialPreview(World& world);
    void EditMaterialParameters(MeshRenderer& mesh, const std::string& path,
        std::optional<MaterialOverrides>& instance, bool preview, bool layer = false);
    void EditMaterialLayers(MeshRenderer& mesh, bool preview);
    void DragScript(const ScriptBehavior& asset);
    void HandleScriptOpen(const std::string& file);
    void CreateScriptInspector(World& world);
    void AcceptScriptDrop(World& world, uint32_t entity);
    void ChangeScripts(World& world, uint32_t entity, ScriptBehaviors bindings);
    void CreateInspector(World* world);
    void CreateViewport(World* world);
    void CreateStatistics(World* world, float deltaTime);
    void CreateToolbar(World* world);
    void CreateAssetBrowser(World* world);
    void CreateConsole();
    void CreateJobPanel();
    void CreateMaterialPanel();
    void CreateScriptPanel(World* world);
    void PumpSceneLoad(World* world);
    void RetireScene(std::unique_ptr<World> world);
    
    // Gizmo манипуляторы
    void HandleGizmo(World* world);
    void HandleEditShortcuts(World* world);
    bool DrawGizmo(World* world, uint32_t entity);
    void FrameSelection(World* world);
    void CreatePrimitive(World* world, int primitiveType, const char* name);
    void SaveScene(World* world, const char* path);
    void LoadScene(World* world, const char* path);
    void NewScene(World* world);

    struct SceneEdit {
        uint32_t entity;
        std::function<void(World&)> toggle;
    };
    static constexpr size_t EditHistoryLimit = 64;
    bool CanEditScene() const;
    void RecordEdit(SceneEdit edit);
    void RecordEntityEdit(World& world, uint32_t entity, bool remove);
    void DeleteSelection(World* world);
    void UndoEdit(World* world);
    void RedoEdit(World* world);
    void ApplyEdit(World* world, size_t index);
    template<typename Component>
    void RecordComponentEdit(const Component& component, uint32_t control = 0);
    template<typename Component>
    void RecordInspectorEdit(const Component& component);
    template<typename Component, typename Value, typename Widget>
    void EditInspectorValue(const Component& component, Value& field, Widget widget);
    static void AllocateImGuiSrvDescriptor(ImGui_ImplDX12_InitInfo* info,
                                           D3D12_CPU_DESCRIPTOR_HANDLE* outCpuHandle,
                                           D3D12_GPU_DESCRIPTOR_HANDLE* outGpuHandle);
    static void FreeImGuiSrvDescriptor(ImGui_ImplDX12_InitInfo* info,
                                       D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
                                       D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle);
    
    // Выбранная сущность
    uint32_t m_selectedEntity;
    bool m_hasSelectedEntity;
    std::vector<SceneEdit> m_editHistory;
    size_t m_editCursor = 0;
    uint32_t m_editControl = 0;
    uint32_t m_gizmoEditEntity = 0;
    float m_gizmoStartRadius = 0;

    struct MeshDrop {
        ResourceHandle resource;
        DirectX::XMFLOAT3 position;
    };
    std::vector<MeshDrop> m_meshDrops;

    struct MaterialPreview {
        MeshRenderer mesh;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        float yaw = 0.3f, pitch = -0.15f, distance = 3.9f;
        bool open = false, focus = false, visible = false;
    } m_preview;
    
    // Режим редактора
    bool m_isPlayMode;
    std::string m_sceneName = "Sandbox";
    bool m_resetLayout = false;
    bool m_layoutInitialized = false;
    
    // Gizmo настройки
    GizmoOperation m_gizmoOperation;
    GizmoMode m_gizmoMode;
    bool m_useSnap;
    float m_snapValues[3]; // для translate, rotate, scale
    
    // Статистика
    float m_frameTime;
    float m_fps;
    int m_frameCount;
    float m_fpsTimer;
    
    // Показывать ли панели
    bool m_showSceneHierarchy;
    bool m_showInspector;
    bool m_showViewport;
    bool m_showStatistics;
    bool m_showAssetBrowser;
    bool m_showConsole;
    bool m_showDemo;
    
    // Viewport настройки
    bool m_viewportFocused;
    bool m_viewportHovered;
    float m_viewportX;
    float m_viewportY;
    float m_viewportWidth;
    float m_viewportHeight;
    float m_viewportRenderX;
    float m_viewportRenderY;
    
    int m_renderedObjects;
    int m_activeCollisions;
    size_t m_estimatedResourceBytes;
    int m_resourceCount;
    
    bool m_dx12BackendInitialized;
    D3D12_CPU_DESCRIPTOR_HANDLE m_imguiSrvCpuStart;
    D3D12_GPU_DESCRIPTOR_HANDLE m_imguiSrvGpuStart;
    UINT m_imguiSrvDescriptorSize;
    std::vector<uint8_t> m_imguiSrvDescriptorUsed;
    
    // Инициализирован ли ImGui
    bool m_initialized;
    
    // Ссылка на рендер адаптер
    RenderAdapter* m_renderer;
    JobSystem* m_jobs = nullptr;
    ResourceManager* m_resources = nullptr;
    RenderSystem* m_renderSystem = nullptr;
    ScriptSystem* m_scripts = nullptr;
    AudioScene* m_audio = nullptr;
    std::string m_audioError;
    bool m_lowPass = false, m_echo = false, m_ducking = true, m_occlusion = true;
    void CreateAudioPanel(World& world);
    void StartAudio();
    bool m_labInteractive = true;
    std::function<void()> m_loadDemo;
    std::function<void(size_t)> m_createScene;
    struct SceneMailbox {
        std::mutex mutex;
        std::atomic<bool> cancelled{false};
        std::unique_ptr<SceneDocument> document;
        std::string error;
    };
    std::shared_ptr<SceneMailbox> m_sceneMailbox;
    JobGroup m_sceneLoad, m_sceneCleanup;
    std::unique_ptr<SceneDocument> m_sceneDocument;
    std::unique_ptr<World> m_buildWorld;
    std::unordered_map<uint32_t, uint32_t> m_sceneIds;
    size_t m_sceneCursor = 0, m_hierarchyCursor = 0;
};
