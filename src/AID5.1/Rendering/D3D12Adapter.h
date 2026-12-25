#pragma once

#include "RenderAdapter.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <DirectXMath.h>
#include <memory>
#include <vector>

using Microsoft::WRL::ComPtr;

struct Vertex {
    DirectX::XMFLOAT3 position;
    DirectX::XMFLOAT4 color;
    DirectX::XMFLOAT2 uv{0.0f, 0.0f};
    DirectX::XMFLOAT3 normal{};
};

struct ObjectConstants {
    DirectX::XMFLOAT4X4 worldViewProj;
    DirectX::XMFLOAT4X4 world;
    DirectX::XMFLOAT4 objectColor;
    float lighting = 0.0f;
    float uvScale = 1.0f;
    float useVertexColor = 1.0f;
    float padding = 0.0f;
    DirectX::XMFLOAT4 tint{1, 1, 1, 1};
    float custom[20]{};
};

class D3D12Adapter : public RenderAdapter, public ResourceUploader {
public:
    D3D12Adapter();
    ~D3D12Adapter() override;
    
    bool Initialize(HWND hwnd, int width, int height) override;
    void Shutdown() override;
    static void RunRenderTest();
    
    void BeginFrame() override;
    void EndFrame() override;
    void Resize(int width, int height) override;
    
    void Clear(float r, float g, float b, float a) override;
    
    // Новые методы для ECS
    void SetModelMatrix(const DirectX::XMMATRIX& model) override;
    void SetViewMatrix(const DirectX::XMMATRIX& view) override;
    void SetProjectionMatrix(const DirectX::XMMATRIX& projection) override;
    void SetColor(float r, float g, float b, float a) override;
    Matrix4 GetViewProjection() const override;
    const std::string& BindMaterial(const PreparedObject& object, const Material& material,
        const MaterialTextures& textures, float layerOpacity = 1.0f) override;
    bool HasSurfaceInputs(const PipelineKey& key) override;
    const std::vector<ShaderParameter>& Parameters(const PipelineKey& key) override;
    void BeginParallelDraws() override;
    void EndParallelDraws(JobSystem& jobs) override;
    void DrawInstances(PrimitiveType primitive, const std::shared_ptr<GpuAsset>& mesh,
        const std::vector<PreparedObject>& objects) override;
    void ResetMaterialBinding() override;
    void ClearMaterialPipelines() override;
    size_t PipelineCount() const override;
    size_t PipelineSwitches() const override { return m_pipelineSwitches; }
    void DrawMesh(const std::shared_ptr<GpuAsset>& mesh) override;
    std::shared_ptr<GpuAsset> Upload(const AssetData& data) override;
    void SetVSync(bool enabled) override { m_vsync = enabled; }
    void FlushGpu() override { WaitForGpu(); }
    void SetViewportRect(float x, float y, float width, float height) override;
    void ResetViewportRect() override;
    
    void DrawTriangle() override;
    void DrawQuad() override;
    void DrawCube() override;
    
    void SetObjectTransform(float x, float y, float scale, float rotation) override;
    
    // UI методы
    void DrawUIRect(float x, float y, float width, float height, float r, float g, float b, float a) override;
    
    // Для отладки
    UINT GetCurrentObjectIndex() const;
    
    // Методы для ImGui
    ID3D12Device* GetDevice() const { return m_device.Get(); }
    ID3D12CommandQueue* GetCommandQueue() const { return m_commandQueue.Get(); }
    ID3D12GraphicsCommandList* GetCommandList() const { return m_commandList.Get(); }
    ID3D12DescriptorHeap* GetSRVHeap() const { return m_imguiSrvHeap.Get(); }
    void BeginMaterialPreview(D3D12_CPU_DESCRIPTOR_HANDLE srv, const DirectX::XMFLOAT3& eye);
    void EndMaterialPreview();
    static constexpr UINT GetFrameCount() { return 2; }

private:
    bool CreateDevice();
    bool CreateCommandObjects();
    bool CreateSwapChain(HWND hwnd, int width, int height);
    bool CreateRtvDescriptorHeap();
    bool CreateDsvDescriptorHeap();
    bool CreateImGuiDescriptorHeap();
    bool CreateRenderTargets();
    bool CreateDepthStencil();
    bool CreateRootSignature();
    struct Pipeline {
        ComPtr<ID3D12PipelineState> state;
        std::string error;
        std::vector<ShaderParameter> parameters;
        bool surfaceInputs = false;
    };
    const Pipeline& GetPipeline(const PipelineKey& key);
    ComPtr<ID3D12PipelineState> CreatePipelineState(const PipelineKey& key, Pipeline& pipeline);
    void BindTextures(const MaterialTextures& textures);
    bool CreateGeometry();
    
    void UpdateConstantBuffer();
    void SetObject(const PreparedObject& object);
    // Pixel constants live in b1, leaving all 20 reflected custom floats in b0 available.
    struct SurfaceConstants {
        float metallic = 0, roughness = 0.5f, normalStrength = 1, ambientOcclusion = 1;
        DirectX::XMFLOAT3 emissiveColor{};
        float opacity = 1;
        DirectX::XMFLOAT3 eye{};
        float opacityCutoff = 0.5f;
        UINT mapMask = 0, blendMode = 0;
        float layerOpacity = 1;
        UINT isLayer = 0;
    };
    using TextureHandles = std::array<D3D12_GPU_DESCRIPTOR_HANDLE, 1 + SurfaceMapCount>;
    struct DrawPacket {
        ID3D12PipelineState* pipeline;
        TextureHandles textures;
        SurfaceConstants surface;
        D3D12_GPU_VIRTUAL_ADDRESS constants;
        D3D12_VERTEX_BUFFER_VIEW vertices;
        D3D12_INDEX_BUFFER_VIEW indices{};
        UINT count, instances;
        UINT stencilRef = 0;
        bool clearStencil = false;
    };
    struct DrawList {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commands;
    };
    void SetSceneState(ID3D12GraphicsCommandList* list) const;
    void SubmitSceneLists(UINT count, ID3D12CommandList* const* lists);
    void RecordGeometry(ID3D12GraphicsCommandList* list, const DrawPacket& draw) const;
    PipelineKey::Pass m_boundPass = PipelineKey::Pass::Single;
    UINT m_stencilRef = 0;
    bool m_collectDraws = false;
    std::vector<DrawPacket> m_draws;
    void FinishUploads(UINT64 fenceValue);
    void RetireUploads();
    bool CreateFallbackTexture();
    void WaitForGpu();
    void MoveToNextFrame();
    
    static const UINT FrameCount = 2;
    DrawList m_drawLists[FrameCount][2];
    UINT m_frameIndex;
    
    ComPtr<ID3D12Device> m_device;
    ComPtr<IDXGIFactory4> m_factory;
    ComPtr<IDXGISwapChain3> m_swapChain;
    
    ComPtr<ID3D12CommandQueue> m_commandQueue;
    ComPtr<ID3D12CommandAllocator> m_commandAllocators[FrameCount];
    ComPtr<ID3D12GraphicsCommandList> m_commandList;
    
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap> m_dsvHeap;
    ComPtr<ID3D12DescriptorHeap> m_imguiSrvHeap;
    
    ComPtr<ID3D12Resource> m_renderTargets[FrameCount];
    ComPtr<ID3D12Resource> m_depthStencil;
    ComPtr<ID3D12Resource> m_previewColor, m_previewDepth;
    
    ComPtr<ID3D12RootSignature> m_rootSignature;
    std::map<PipelineKey, Pipeline> m_pipelines;
    ID3D12PipelineState* m_defaultPipeline = nullptr;
    ID3D12PipelineState* m_boundPipeline = nullptr;
    size_t m_pipelineSwitches = 0;
    
    // Геометрия
    ComPtr<ID3D12Resource> m_triangleVertexBuffer;
    ComPtr<ID3D12Resource> m_quadVertexBuffer;
    ComPtr<ID3D12Resource> m_cubeVertexBuffer;
    
    D3D12_VERTEX_BUFFER_VIEW m_triangleVertexBufferView;
    D3D12_VERTEX_BUFFER_VIEW m_quadVertexBufferView;
    D3D12_VERTEX_BUFFER_VIEW m_cubeVertexBufferView;
    
    // Для множественных объектов
    struct FrameConstants {
        ComPtr<ID3D12Resource> buffer;
        std::vector<ComPtr<ID3D12Resource>> retired;
        UINT8* data = nullptr;
        size_t capacity = 0;
    };
    void ReserveConstants(FrameConstants& frame, size_t count);
    FrameConstants m_constants[FrameCount];
    UINT m_currentObjectIndex;
    
    // UI буферы
    ComPtr<ID3D12Resource> m_uiVertexBuffer;
    D3D12_VERTEX_BUFFER_VIEW m_uiVertexBufferView;
    UINT8* m_uiVertexDataBegin;
    
    ComPtr<ID3D12Fence> m_fence;
    UINT64 m_fenceValues[FrameCount];
    UINT64 m_nextFenceValue = 1;
    HANDLE m_fenceEvent;
    
    UINT m_rtvDescriptorSize;
    UINT m_dsvDescriptorSize;
    UINT m_cbvDescriptorSize;
    
    int m_width;
    int m_height;
    
    D3D12_VIEWPORT m_viewport;
    D3D12_RECT m_scissorRect;
    
    // Матрицы и константы
    DirectX::XMMATRIX m_modelMatrix;
    DirectX::XMMATRIX m_viewMatrix;
    DirectX::XMMATRIX m_projectionMatrix;
    DirectX::XMFLOAT4 m_currentColor;
    
    ObjectConstants m_objectConstants;
    
    float m_clearColor[4];
    struct DescriptorPool;
    struct D3DAsset;
    std::shared_ptr<DescriptorPool> m_textureDescriptors;
    ComPtr<ID3D12DescriptorHeap> m_textureHeap;
    std::shared_ptr<GpuAsset> m_whiteTexture;
    TextureHandles m_boundTextures{};
    SurfaceConstants m_surface;
    DirectX::XMFLOAT3 m_cameraEye{};
    std::vector<std::shared_ptr<D3DAsset>> m_pendingUploads, m_uploads;
    std::vector<std::shared_ptr<GpuAsset>> m_frameAssets[FrameCount];
    bool m_recording = false, m_prepared = false, m_vsync = true;
};
