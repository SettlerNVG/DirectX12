#include "D3D12Adapter.h"
#include "SurfaceShader.h"
#include "PrimitiveGeometry.h"
#include "../Systems/RenderSystem.h"
#include "../ECS/World.h"
#include "../Components/Transform.h"
#include "../Utils/Logger.h"
#include <algorithm>
#include <d3dcompiler.h>
#include <d3d12shader.h>
#include <pix.h>
#include <filesystem>
#include <fstream>
#include <cstddef>
#include <cmath>
#include <iterator>
#include <stdexcept>
#include <cstring>
#include <mutex>
#include <limits>
#include "../Profiling/Profiler.h"

struct D3D12Adapter::DescriptorPool {
    std::mutex mutex;
    std::vector<UINT> free;
    UINT Allocate() {
        std::lock_guard<std::mutex> lock(mutex);
        if (free.empty()) throw std::runtime_error("Texture descriptor capacity exhausted");
        const UINT slot = free.back(); free.pop_back(); return slot;
    }
    void Release(UINT slot) { std::lock_guard<std::mutex> lock(mutex); free.push_back(slot); }
};
struct D3D12Adapter::D3DAsset : GpuAsset {
    ResourceKind kind = ResourceKind::Mesh;
    ComPtr<ID3D12Resource> vertex, index, texture;
    std::vector<ComPtr<ID3D12Resource>> uploads;
    ComPtr<ID3D12Fence> fence;
    UINT64 readyFence = 0;
    D3D12_VERTEX_BUFFER_VIEW vb{};
    D3D12_INDEX_BUFFER_VIEW ib{};
    UINT indexCount = 0, descriptor = 0;
    D3D12_GPU_DESCRIPTOR_HANDLE srv{};
    std::shared_ptr<DescriptorPool> pool;
    ~D3DAsset() override { if (pool) pool->Release(descriptor); }
    bool IsReady() const override {
        if (!readyFence || !fence) return false;
        const auto completed = fence->GetCompletedValue();
        return completed != (std::numeric_limits<UINT64>::max)() && completed >= readyFence;
    }
};

namespace {
constexpr UINT PreviewSize = 768;
constexpr UINT SurfaceWords = 16;

// Keep t1 for instance data in the vertex shader. Pixel inputs occupy t0 and t2..t7.
constexpr UINT TextureRoot(size_t slot) {
    return slot == 0 ? 1 : static_cast<UINT>(slot + 3);
}

class SurfaceInclude final : public ID3DInclude {
public:
    HRESULT __stdcall Open(D3D_INCLUDE_TYPE type, LPCSTR name, LPCVOID, LPCVOID* data, UINT* size) override {
        if (type != D3D_INCLUDE_LOCAL || std::strcmp(name, "AIDSurface.hlsli") != 0) return E_FAIL;
        *data = SurfaceShader;
        *size = sizeof(SurfaceShader) - 1;
        used = true;
        return S_OK;
    }
    HRESULT __stdcall Close(LPCVOID) override { return S_OK; }
    bool used = false;
};

void TransitionPreview(ID3D12GraphicsCommandList* list, ID3D12Resource* target,
    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &barrier);
}

template<size_t N>
std::array<Vertex, N> PrimitiveVertices(const PrimitiveGeometry::Position (&positions)[N]) {
    std::array<Vertex, N> vertices{};
    for (size_t i = 0; i < N; ++i) {
        const auto& p = positions[i];
        vertices[i].position = DirectX::XMFLOAT3(p.data());
        vertices[i].color = {1, 1, 1, 1};
        vertices[i].uv = {p[0] + 0.5f, 0.5f - p[1]};
    }
    return vertices;
}

auto CubeVertices() {
    using namespace PrimitiveGeometry;
    constexpr Position normals[] = {{0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
    std::array<Vertex, std::size(CubeIndices)> vertices{};
    for (size_t i = 0; i < vertices.size(); ++i) {
        const auto& p = Cube[CubeIndices[i]];
        const auto& normal = normals[i / 6];
        vertices[i].position = DirectX::XMFLOAT3(p.data());
        vertices[i].color = {1, 1, 1, 1};
        vertices[i].uv = DirectX::XMFLOAT2(ProjectFaceUV(p, normal).data());
        vertices[i].normal = DirectX::XMFLOAT3(normal.data());
    }
    return vertices;
}

void CheckHr(HRESULT hr, const char* operation) {
    if (FAILED(hr)) throw std::runtime_error(std::string(operation) + " failed, HRESULT=" + std::to_string(static_cast<unsigned long>(hr)));
}
void ValidateMaterialShader(ID3DBlob* bytes, bool vertex, bool surfaceInputs, std::vector<ShaderParameter>& parameters) {
    ComPtr<ID3D12ShaderReflection> reflection;
    CheckHr(D3DReflect(bytes->GetBufferPointer(), bytes->GetBufferSize(),
        IID_PPV_ARGS(&reflection)), "D3DReflect");
    D3D12_SHADER_DESC desc{};
    CheckHr(reflection->GetDesc(&desc), "Shader description");
    for (UINT i = 0; i < desc.BoundResources; ++i) {
        D3D12_SHADER_INPUT_BIND_DESC binding{};
        CheckHr(reflection->GetResourceBindingDesc(i, &binding), "Shader binding");
        if (surfaceInputs && !vertex && !binding.Space && binding.BindCount == 1) {
            if (binding.Type == D3D_SIT_CBUFFER && binding.BindPoint == 1 &&
                std::strcmp(binding.Name, "SurfaceConstants") == 0) {
                D3D12_SHADER_BUFFER_DESC surface{};
                CheckHr(reflection->GetConstantBufferByName(binding.Name)->GetDesc(&surface), "SurfaceConstants description");
                if (surface.Size != SurfaceWords * sizeof(UINT)) throw std::runtime_error("Invalid SurfaceConstants layout");
                continue;
            }
            if (binding.Type == D3D_SIT_TEXTURE && binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D &&
                binding.ReturnType == D3D_RETURN_TYPE_FLOAT && binding.BindPoint >= 2 &&
                binding.BindPoint < 2 + SurfaceMapCount) continue;
        }
        if (binding.BindPoint || binding.Space || binding.BindCount != 1)
            throw std::runtime_error(std::string("Expected one resource at slot 0, space 0: ") + binding.Name);
        if (!vertex && (binding.Type == D3D_SIT_SAMPLER ||
            (binding.Type == D3D_SIT_TEXTURE && binding.Dimension == D3D_SRV_DIMENSION_TEXTURE2D &&
             binding.ReturnType == D3D_RETURN_TYPE_FLOAT))) continue;
        if (binding.Type != D3D_SIT_CBUFFER || std::strcmp(binding.Name, "ObjectConstants") != 0)
            throw std::runtime_error(std::string("Unsupported resource: ") + binding.Name);

        auto* buffer = reflection->GetConstantBufferByName(binding.Name);
        D3D12_SHADER_BUFFER_DESC layout{};
        CheckHr(buffer->GetDesc(&layout), "ObjectConstants description");
        if (layout.Size > sizeof(ObjectConstants)) throw std::runtime_error("ObjectConstants is too large");
        struct Field { const char* name; UINT offset, size; };
        constexpr Field fields[] = {{"gWorldViewProj", 0, 64}, {"gWorld", 64, 64},
            {"gObjectColor", 128, 16}, {"gLighting", 144, 4}, {"gUvScale", 148, 4},
            {"gUseVertexColor", 152, 4}, {"gTint", 160, 16}};
        for (UINT j = 0; j < layout.Variables; ++j) {
            auto* var = buffer->GetVariableByIndex(j);
            D3D12_SHADER_VARIABLE_DESC info{};
            D3D12_SHADER_TYPE_DESC type{};
            CheckHr(var->GetDesc(&info), "Constant description");
            CheckHr(var->GetType()->GetDesc(&type), "Constant type");
            const auto match = std::find_if(std::begin(fields), std::end(fields), [&](const Field& field) {
                return std::strcmp(field.name, info.Name) == 0 && field.offset == info.StartOffset &&
                    field.size == info.Size && type.Type == D3D_SVT_FLOAT && !type.Elements &&
                    type.Class == (field.size == 64 ? D3D_SVC_MATRIX_COLUMNS :
                        field.size == 16 ? D3D_SVC_VECTOR : D3D_SVC_SCALAR);
            });
            if (match != std::end(fields)) continue;
            if (std::strlen(info.Name) > 64 || info.StartOffset < offsetof(ObjectConstants, custom) || info.StartOffset % 4 ||
                info.StartOffset > sizeof(ObjectConstants) - 4 || info.Size != 4 ||
                type.Type != D3D_SVT_FLOAT || type.Class != D3D_SVC_SCALAR || type.Elements)
                throw std::runtime_error(std::string("Incompatible ObjectConstants field: ") + info.Name);
            float initial = 0;
            if (info.DefaultValue) std::memcpy(&initial, info.DefaultValue, sizeof(initial));
            if (!std::isfinite(initial)) throw std::runtime_error("Invalid shader default");
            bool found = false;
            for (const auto& param : parameters) {
                if (param.name == info.Name && param.offset == info.StartOffset && param.initial == initial)
                    found = true;
                else if (param.name == info.Name || param.offset == info.StartOffset)
                    throw std::runtime_error("Conflicting shader parameters");
            }
            if (!found) parameters.push_back({info.Name, info.StartOffset, initial});
        }
    }
    if (!vertex) {
        if (desc.OutputParameters != 1) throw std::runtime_error("Expected one pixel output");
        D3D12_SIGNATURE_PARAMETER_DESC output{};
        CheckHr(reflection->GetOutputParameterDesc(0, &output), "Pixel output");
        if (output.SystemValueType != D3D_NAME_TARGET || output.SemanticIndex != 0 ||
            output.ComponentType != D3D_REGISTER_COMPONENT_FLOAT32 || output.Mask != 15)
            throw std::runtime_error("Expected float4 SV_Target0");
    } else {
        for (UINT i = 0; i < desc.InputParameters; ++i) {
            D3D12_SIGNATURE_PARAMETER_DESC input{};
            CheckHr(reflection->GetInputParameterDesc(i, &input), "Vertex input");
            const unsigned mask = _stricmp(input.SemanticName, "POSITION") == 0 ? 7 :
                _stricmp(input.SemanticName, "COLOR") == 0 ? 15 :
                _stricmp(input.SemanticName, "TEXCOORD") == 0 ? 3 :
                _stricmp(input.SemanticName, "NORMAL") == 0 ? 7 : 0;
            if (input.SemanticIndex || !mask || input.Mask != mask || input.ComponentType != D3D_REGISTER_COMPONENT_FLOAT32)
                throw std::runtime_error(std::string("Invalid vertex input: ") + input.SemanticName);
        }
    }
}

D3D12_RESOURCE_DESC BufferDesc(UINT64 size) {
    D3D12_RESOURCE_DESC desc{}; desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size; desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
    desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; return desc;
}
DXGI_FORMAT ToDxgi(TextureFormat format) {
    switch (format) {
        case TextureFormat::Rgba8: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case TextureFormat::Bgra8: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case TextureFormat::BC1: return DXGI_FORMAT_BC1_UNORM;
        case TextureFormat::BC2: return DXGI_FORMAT_BC2_UNORM;
        case TextureFormat::BC3: return DXGI_FORMAT_BC3_UNORM;
        case TextureFormat::BC4: return DXGI_FORMAT_BC4_UNORM;
        case TextureFormat::BC5: return DXGI_FORMAT_BC5_UNORM;
        case TextureFormat::BC7: return DXGI_FORMAT_BC7_UNORM;
    }
    throw std::runtime_error("Unknown texture format");
}
}

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

using namespace DirectX;

D3D12Adapter::D3D12Adapter()
    : m_frameIndex(0)
    , m_rtvDescriptorSize(0)
    , m_dsvDescriptorSize(0)
    , m_cbvDescriptorSize(0)
    , m_width(0)
    , m_height(0)
    , m_fenceEvent(nullptr)
    , m_uiVertexDataBegin(nullptr)
    , m_currentObjectIndex(0) {
    
    m_clearColor[0] = 0.038f;
    m_clearColor[1] = 0.055f;
    m_clearColor[2] = 0.075f;
    m_clearColor[3] = 1.0f;
    
    for (UINT i = 0; i < FrameCount; i++) {
        m_fenceValues[i] = 0;
    }
    
    m_modelMatrix = XMMatrixIdentity();
    m_viewMatrix = XMMatrixIdentity();
    m_projectionMatrix = XMMatrixIdentity();
    m_currentColor = XMFLOAT4(1.0f, 1.0f, 1.0f, 1.0f);
    
    XMStoreFloat4x4(&m_objectConstants.worldViewProj, XMMatrixIdentity());
    m_objectConstants.objectColor = m_currentColor;
}

D3D12Adapter::~D3D12Adapter() {
    Shutdown();
}

bool D3D12Adapter::Initialize(HWND hwnd, int width, int height) {
    LOG_INFO("Initializing DirectX 12 Adapter...");
    
    m_width = width;
    m_height = height;
    
    if (!CreateDevice()) return false;
    if (!CreateCommandObjects()) return false;
    if (hwnd && !CreateSwapChain(hwnd, width, height)) return false;
    if (!CreateRtvDescriptorHeap()) return false;
    if (!CreateDsvDescriptorHeap()) return false;
    if (!CreateImGuiDescriptorHeap()) return false;
    if (!CreateRenderTargets()) return false;
    if (!CreateDepthStencil()) return false;
    if (!CreateRootSignature()) return false;
    const auto& pipeline = GetPipeline({});
    if (!pipeline.state) {
        LOG_ERROR(pipeline.error);
        return false;
    }
    m_defaultPipeline = pipeline.state.Get();
    if (!CreateGeometry()) return false;
    
    m_viewport.TopLeftX = 0.0f;
    m_viewport.TopLeftY = 0.0f;
    m_viewport.Width = static_cast<float>(width);
    m_viewport.Height = static_cast<float>(height);
    m_viewport.MinDepth = 0.0f;
    m_viewport.MaxDepth = 1.0f;
    
    m_scissorRect.left = 0;
    m_scissorRect.top = 0;
    m_scissorRect.right = width;
    m_scissorRect.bottom = height;
    
    // Установка проекционной матрицы по умолчанию
    float aspectRatio = static_cast<float>(width) / static_cast<float>(height);
    m_projectionMatrix = XMMatrixPerspectiveFovLH(XM_PIDIV4, aspectRatio, 0.1f, 100.0f);
    
    // Установка матрицы вида по умолчанию
    XMVECTOR eye = XMVectorSet(0.0f, 0.0f, -5.0f, 1.0f);
    XMVECTOR at = XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f);
    XMVECTOR up = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    SetViewMatrix(XMMatrixLookAtLH(eye, at, up));
    if (!CreateFallbackTexture()) return false;
    
    LOG_INFO("DirectX 12 Adapter initialized successfully");
    return true;
}

void D3D12Adapter::Shutdown() {
    if (!m_fenceEvent) return;
    // Teardown is also called by the destructor after a failed initialization.
    try { WaitForGpu(); }
    catch (const std::exception& e) { LOG_ERROR(std::string("GPU shutdown: ") + e.what()); }
    m_recording = false;
    m_boundTextures = {};
    m_whiteTexture.reset();
    for (auto& assets : m_frameAssets) assets.clear();
    m_pendingUploads.clear(); m_uploads.clear();
    m_defaultPipeline = m_boundPipeline = nullptr;
    m_pipelines.clear();
    m_previewColor.Reset();
    m_previewDepth.Reset();
    for (auto& frame : m_constants) frame = {};
    
    if (m_fenceEvent) {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
    
    LOG_INFO("DirectX 12 Adapter shut down");
}

bool D3D12Adapter::CreateDevice() {
    UINT dxgiFactoryFlags = 0;
    
#if defined(_DEBUG)
    ComPtr<ID3D12Debug> debugController;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugController)))) {
        debugController->EnableDebugLayer();
        dxgiFactoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
    }
#endif
    
    if (FAILED(CreateDXGIFactory2(dxgiFactoryFlags, IID_PPV_ARGS(&m_factory)))) {
        LOG_ERROR("Failed to create DXGI factory");
        return false;
    }
    
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device)))) {
        LOG_ERROR("Failed to create D3D12 device");
        return false;
    }
    
    m_rtvDescriptorSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    m_dsvDescriptorSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    m_cbvDescriptorSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    
    return true;
}

bool D3D12Adapter::CreateCommandObjects() {
    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    
    if (FAILED(m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_commandQueue)))) {
        LOG_ERROR("Failed to create command queue");
        return false;
    }
    
    for (UINT i = 0; i < FrameCount; i++) {
        if (FAILED(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, 
            IID_PPV_ARGS(&m_commandAllocators[i])))) {
            LOG_ERROR("Failed to create command allocator");
            return false;
        }
    }
    
    if (FAILED(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, 
        m_commandAllocators[0].Get(), nullptr, IID_PPV_ARGS(&m_commandList)))) {
        LOG_ERROR("Failed to create command list");
        return false;
    }
    
    CheckHr(m_commandList->Close(), "Close initial command list");
    for (auto& frame : m_drawLists) {
        for (auto& worker : frame) {
            CheckHr(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(&worker.allocator)), "Create draw allocator");
            CheckHr(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                worker.allocator.Get(), nullptr, IID_PPV_ARGS(&worker.commands)), "Create draw list");
            CheckHr(worker.commands->Close(), "Close initial draw list");
        }
    }

    if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)))) {
        LOG_ERROR("Failed to create fence");
        return false;
    }
    
    m_fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (!m_fenceEvent) {
        LOG_ERROR("Failed to create fence event");
        return false;
    }
    
    return true;
}

bool D3D12Adapter::CreateSwapChain(HWND hwnd, int width, int height) {
    DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
    swapChainDesc.Width = width;
    swapChainDesc.Height = height;
    swapChainDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapChainDesc.SampleDesc.Count = 1;
    swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapChainDesc.BufferCount = FrameCount;
    swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    
    ComPtr<IDXGISwapChain1> swapChain;
    if (FAILED(m_factory->CreateSwapChainForHwnd(m_commandQueue.Get(), hwnd, 
        &swapChainDesc, nullptr, nullptr, &swapChain))) {
        LOG_ERROR("Failed to create swap chain");
        return false;
    }
    
    if (FAILED(swapChain.As(&m_swapChain))) {
        LOG_ERROR("Failed to cast swap chain");
        return false;
    }
    
    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
    
    return true;
}

bool D3D12Adapter::CreateRtvDescriptorHeap() {
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
    rtvHeapDesc.NumDescriptors = FrameCount + 1;
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    
    if (FAILED(m_device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap)))) {
        LOG_ERROR("Failed to create RTV descriptor heap");
        return false;
    }
    
    return true;
}

bool D3D12Adapter::CreateDsvDescriptorHeap() {
    D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc = {};
    dsvHeapDesc.NumDescriptors = 2;
    dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    
    if (FAILED(m_device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_dsvHeap)))) {
        LOG_ERROR("Failed to create DSV descriptor heap");
        return false;
    }
    
    D3D12_DESCRIPTOR_HEAP_DESC textureHeapDesc = {};
    textureHeapDesc.NumDescriptors = 2048;
    textureHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    textureHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(m_device->CreateDescriptorHeap(&textureHeapDesc, IID_PPV_ARGS(&m_textureHeap)))) {
        LOG_ERROR("Failed to create texture descriptor heap");
        return false;
    }
    m_textureDescriptors = std::make_shared<DescriptorPool>();
    for (UINT i = textureHeapDesc.NumDescriptors; i > 0; --i) m_textureDescriptors->free.push_back(i - 1);
    
    return true;
}

bool D3D12Adapter::CreateImGuiDescriptorHeap() {
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.NumDescriptors = 16;
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

    if (FAILED(m_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_imguiSrvHeap)))) {
        LOG_ERROR("Failed to create ImGui SRV descriptor heap");
        return false;
    }

    return true;
}

bool D3D12Adapter::CreateRenderTargets() {
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    
    for (UINT i = 0; i < FrameCount; i++) {
        if (!m_swapChain) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = m_width;
            desc.Height = m_height;
            desc.DepthOrArraySize = desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            D3D12_CLEAR_VALUE clear{};
            clear.Format = desc.Format;
            std::copy_n(m_clearColor, 4, clear.Color);
            CheckHr(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, &clear, IID_PPV_ARGS(&m_renderTargets[i])), "Offscreen target");
        } else if (FAILED(m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_renderTargets[i])))) {
            LOG_ERROR("Failed to get swap chain buffer");
            return false;
        }
        
        m_device->CreateRenderTargetView(m_renderTargets[i].Get(), nullptr, rtvHandle);
        rtvHandle.ptr += m_rtvDescriptorSize;
    }
    
    return true;
}

bool D3D12Adapter::CreateDepthStencil() {
    D3D12_RESOURCE_DESC depthStencilDesc = {};
    depthStencilDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    depthStencilDesc.Width = m_width;
    depthStencilDesc.Height = m_height;
    depthStencilDesc.DepthOrArraySize = 1;
    depthStencilDesc.MipLevels = 1;
    depthStencilDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    depthStencilDesc.SampleDesc.Count = 1;
    depthStencilDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    
    D3D12_CLEAR_VALUE clearValue = {};
    clearValue.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    clearValue.DepthStencil.Depth = 1.0f;
    clearValue.DepthStencil.Stencil = 0;
    
    D3D12_HEAP_PROPERTIES heapProps = {};
    heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
    
    if (FAILED(m_device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, 
        &depthStencilDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearValue, 
        IID_PPV_ARGS(&m_depthStencil)))) {
        LOG_ERROR("Failed to create depth stencil buffer");
        return false;
    }
    
    m_device->CreateDepthStencilView(m_depthStencil.Get(), nullptr, 
        m_dsvHeap->GetCPUDescriptorHandleForHeapStart());
    
    return true;
}

bool D3D12Adapter::CreateRootSignature() {
    static_assert(sizeof(SurfaceConstants) == SurfaceWords * sizeof(UINT), "Surface constants layout");
    D3D12_DESCRIPTOR_RANGE ranges[1 + SurfaceMapCount]{};
    D3D12_ROOT_PARAMETER parameters[4 + SurfaceMapCount]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    for (size_t i = 0; i < std::size(ranges); ++i) {
        auto& range = ranges[i];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = i == 0 ? 0 : static_cast<UINT>(i + 1);
        auto& table = parameters[TextureRoot(i)];
        table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        table.DescriptorTable = {1, &range};
    }
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    parameters[2].Descriptor.ShaderRegister = 1;
    parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[3].Constants = {1, 0, SurfaceWords};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.MaxAnisotropy = 1;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    
    D3D12_ROOT_SIGNATURE_DESC rootSigDesc = {};
    rootSigDesc.NumParameters = _countof(parameters);
    rootSigDesc.pParameters = parameters;
    rootSigDesc.NumStaticSamplers = 1;
    rootSigDesc.pStaticSamplers = &sampler;
    rootSigDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    
    ComPtr<ID3DBlob> signature;
    ComPtr<ID3DBlob> error;
    
    if (FAILED(D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1, 
        &signature, &error))) {
        if (error) {
            LOG_ERROR("Failed to serialize root signature: " + 
                std::string((char*)error->GetBufferPointer()));
        }
        return false;
    }
    
    if (FAILED(m_device->CreateRootSignature(0, signature->GetBufferPointer(), 
        signature->GetBufferSize(), IID_PPV_ARGS(&m_rootSignature)))) {
        LOG_ERROR("Failed to create root signature");
        return false;
    }
    
    return true;
}

const D3D12Adapter::Pipeline& D3D12Adapter::GetPipeline(const PipelineKey& key) {
    auto [it, inserted] = m_pipelines.try_emplace(key);
    if (inserted) {
        ZoneScopedN("Material.CreatePSO");
        try {
            it->second.state = CreatePipelineState(key, it->second);
        } catch (const std::exception& e) {
            it->second.parameters.clear();
            it->second.error = (key.shader.empty() ? "builtin" : key.shader) + ": " + e.what();
        }
    }
    return it->second;
}

ComPtr<ID3D12PipelineState> D3D12Adapter::CreatePipelineState(const PipelineKey& key, Pipeline& pipeline) {
    static_assert(offsetof(ObjectConstants, lighting) == 144 && offsetof(ObjectConstants, useVertexColor) == 152 &&
        offsetof(ObjectConstants, tint) == 160 &&
        sizeof(ObjectConstants) == 256 && offsetof(ObjectConstants, custom) == 176, "HLSL constant layout");
    static_assert(offsetof(Vertex, uv) == 28 && offsetof(AssetVertex, uv) == 28 &&
        offsetof(Vertex, normal) == 36 && offsetof(AssetVertex, normal) == 36, "HLSL vertex layout");
    const char* shaderCode = R"(
        cbuffer ObjectConstants : register(b0)
        {
            float4x4 gWorldViewProj;
            float4x4 gWorld;
            float4 gObjectColor;
            float gLighting;
            float gUvScale;
            float gUseVertexColor;
            float4 gTint;
        };
        Texture2D gTexture : register(t0);
        SamplerState gSampler : register(s0);
        #include "AIDSurface.hlsli"
        
        ByteAddressBuffer instances : register(t1);
        struct VertexIn
        {
            uint instance : SV_InstanceID;
            float3 PosL : POSITION;
            float4 Color : COLOR;
            float2 UV : TEXCOORD;
            float3 Normal : NORMAL;
        };
        
        struct VertexOut
        {
            float4 PosH : SV_POSITION;
            float4 Color : COLOR;
            float2 UV : TEXCOORD;
            float3 PosW : TEXCOORD1;
            float3 Normal : TEXCOORD2;
        };
        
        VertexOut VS(VertexIn vin)
        {
            VertexOut vout;
            uint address = 256 * vin.instance;
            float4 position = float4(vin.PosL, 1.0f);
            vout.PosH = float4(dot(position, asfloat(instances.Load4(address))),
                               dot(position, asfloat(instances.Load4(address + 16))),
                               dot(position, asfloat(instances.Load4(address + 32))),
                               dot(position, asfloat(instances.Load4(address + 48))));
            float4 x = asfloat(instances.Load4(address + 64));
            float4 y = asfloat(instances.Load4(address + 80));
            float4 z = asfloat(instances.Load4(address + 96));
            vout.PosW = float3(dot(position, x), dot(position, y), dot(position, z));
            vout.Normal = float3(dot(vin.Normal, cross(y.xyz, z.xyz)),
                                 dot(vin.Normal, cross(z.xyz, x.xyz)),
                                 dot(vin.Normal, cross(x.xyz, y.xyz)));
            vout.Color = lerp(1.0f, vin.Color, gUseVertexColor) * asfloat(instances.Load4(address + 128)) * gTint;
            vout.UV = vin.UV * gUvScale;
            return vout;
        }
        
        float4 PS(VertexOut pin) : SV_Target
        {
            float4 surface = gTexture.Sample(gSampler, pin.UV) * pin.Color;
            return ShadeSurface(surface, pin.UV, pin.PosW, pin.Normal, gLighting);
        }
    )";
    
    std::string source;
    if (!key.shader.empty()) {
        std::ifstream file(std::filesystem::u8path(key.shader), std::ios::binary | std::ios::ate);
        if (!file) throw std::runtime_error("Cannot open HLSL shader");
        const auto length = file.tellg();
        if (length <= 0 || length > 1024 * 1024) throw std::runtime_error("Expected 1..1048576 shader bytes");
        source.resize(static_cast<size_t>(length));
        file.seekg(0);
        if (!file.read(source.data(), static_cast<std::streamsize>(source.size())))
            throw std::runtime_error("Cannot read HLSL shader");
        if (source.find('\0') != std::string::npos) throw std::runtime_error("Invalid HLSL text");
        shaderCode = source.c_str();
    }

    UINT compileFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
#ifdef _DEBUG
    compileFlags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif
    SurfaceInclude include;
    const auto compile = [&](const char* entry, const char* profile) {
        ComPtr<ID3DBlob> bytes, errors;
        const auto result = D3DCompile(shaderCode, std::strlen(shaderCode), key.shader.c_str(),
            nullptr, &include, entry, profile, compileFlags, 0, &bytes, &errors);
        if (FAILED(result)) {
            const auto message = errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()),
                errors->GetBufferSize()) : "Compilation failed";
            throw std::runtime_error(std::string(entry) + ": " + message);
        }
        if (!key.shader.empty()) ValidateMaterialShader(bytes.Get(), entry[0] == 'V', include.used, pipeline.parameters);
        return bytes;
    };
    const auto vertexShader = compile("VS", "vs_5_0");
    const auto pixelShader = compile("PS", "ps_5_0");
    pipeline.surfaceInputs = include.used;

    D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, 
          D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, 
          D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28,
          D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 36,
          D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 }
    };
    
    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = { inputLayout, _countof(inputLayout) };
    psoDesc.pRootSignature = m_rootSignature.Get();
    psoDesc.VS = { vertexShader->GetBufferPointer(), vertexShader->GetBufferSize() };
    psoDesc.PS = { pixelShader->GetBufferPointer(), pixelShader->GetBufferSize() };
    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    psoDesc.RasterizerState.FrontCounterClockwise = FALSE;
    psoDesc.RasterizerState.DepthClipEnable = TRUE;
    auto& target = psoDesc.BlendState.RenderTarget[0];
    target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    target.BlendEnable = key.Blends();
    target.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    target.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    target.BlendOp = D3D12_BLEND_OP_ADD;
    target.SrcBlendAlpha = D3D12_BLEND_ONE;
    target.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    target.LogicOp = D3D12_LOGIC_OP_NOOP;
    auto& depth = psoDesc.DepthStencilState;
    const bool overlay = key.pass == PipelineKey::Pass::Overlay;
    const bool layeredBase = key.pass == PipelineKey::Pass::LayeredBase;
    depth.DepthEnable = key.depthTest;
    depth.DepthWriteMask = key.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    depth.DepthFunc = overlay ? D3D12_COMPARISON_FUNC_LESS_EQUAL : D3D12_COMPARISON_FUNC_LESS;
    // Only pixels that passed this object's base draw may receive its overlays.
    depth.StencilEnable = layeredBase || overlay;
    depth.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    depth.StencilWriteMask = layeredBase ? D3D12_DEFAULT_STENCIL_WRITE_MASK : 0;
    depth.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
        layeredBase ? D3D12_STENCIL_OP_REPLACE : D3D12_STENCIL_OP_KEEP,
        overlay ? D3D12_COMPARISON_FUNC_EQUAL : D3D12_COMPARISON_FUNC_ALWAYS};
    depth.BackFace = depth.FrontFace;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    psoDesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    psoDesc.SampleDesc.Count = 1;
    
    ComPtr<ID3D12PipelineState> state;
    CheckHr(m_device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&state)), "CreateGraphicsPipelineState");
    return state;
}

bool D3D12Adapter::CreateGeometry() {
    D3D12_HEAP_PROPERTIES heapProps = {};
    heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;
    
    D3D12_RESOURCE_DESC resourceDesc = {};
    resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resourceDesc.Height = 1;
    resourceDesc.DepthOrArraySize = 1;
    resourceDesc.MipLevels = 1;
    resourceDesc.SampleDesc.Count = 1;
    resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    
    D3D12_RANGE readRange = { 0, 0 };
    
    // Треугольник
    const auto triangleVertices = PrimitiveVertices(PrimitiveGeometry::Triangle);

    const UINT triangleBufferSize = sizeof(triangleVertices);
    resourceDesc.Width = triangleBufferSize;
    
    if (FAILED(m_device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, 
        &resourceDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, 
        IID_PPV_ARGS(&m_triangleVertexBuffer)))) {
        LOG_ERROR("Failed to create triangle vertex buffer");
        return false;
    }
    
    UINT8* pDataBegin;
    m_triangleVertexBuffer->Map(0, &readRange, reinterpret_cast<void**>(&pDataBegin));
    memcpy(pDataBegin, triangleVertices.data(), triangleBufferSize);
    m_triangleVertexBuffer->Unmap(0, nullptr);
    
    m_triangleVertexBufferView.BufferLocation = m_triangleVertexBuffer->GetGPUVirtualAddress();
    m_triangleVertexBufferView.StrideInBytes = sizeof(Vertex);
    m_triangleVertexBufferView.SizeInBytes = triangleBufferSize;
    
    // Квадрат (2 треугольника)
    const auto quadVertices = PrimitiveVertices(PrimitiveGeometry::Quad);

    const UINT quadBufferSize = sizeof(quadVertices);
    resourceDesc.Width = quadBufferSize;
    
    if (FAILED(m_device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, 
        &resourceDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, 
        IID_PPV_ARGS(&m_quadVertexBuffer)))) {
        LOG_ERROR("Failed to create quad vertex buffer");
        return false;
    }
    
    m_quadVertexBuffer->Map(0, &readRange, reinterpret_cast<void**>(&pDataBegin));
    memcpy(pDataBegin, quadVertices.data(), quadBufferSize);
    m_quadVertexBuffer->Unmap(0, nullptr);
    
    m_quadVertexBufferView.BufferLocation = m_quadVertexBuffer->GetGPUVirtualAddress();
    m_quadVertexBufferView.StrideInBytes = sizeof(Vertex);
    m_quadVertexBufferView.SizeInBytes = quadBufferSize;
    
    // Each face needs independent UVs and a flat normal at the shared corners.
    const auto cubeVertices = CubeVertices();

    const UINT cubeVertexBufferSize = sizeof(cubeVertices);
    resourceDesc.Width = cubeVertexBufferSize;
    
    if (FAILED(m_device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, 
        &resourceDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, 
        IID_PPV_ARGS(&m_cubeVertexBuffer)))) {
        LOG_ERROR("Failed to create cube vertex buffer");
        return false;
    }
    
    m_cubeVertexBuffer->Map(0, &readRange, reinterpret_cast<void**>(&pDataBegin));
    memcpy(pDataBegin, cubeVertices.data(), cubeVertexBufferSize);
    m_cubeVertexBuffer->Unmap(0, nullptr);
    
    m_cubeVertexBufferView.BufferLocation = m_cubeVertexBuffer->GetGPUVirtualAddress();
    m_cubeVertexBufferView.StrideInBytes = sizeof(Vertex);
    m_cubeVertexBufferView.SizeInBytes = cubeVertexBufferSize;
    

    // UI буфер
    const UINT uiVertexBufferSize = sizeof(Vertex) * 6;
    resourceDesc.Width = uiVertexBufferSize;
    
    if (FAILED(m_device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE,
        &resourceDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
        IID_PPV_ARGS(&m_uiVertexBuffer)))) {
        LOG_ERROR("Failed to create UI vertex buffer");
        return false;
    }
    
    m_uiVertexBuffer->Map(0, &readRange, reinterpret_cast<void**>(&m_uiVertexDataBegin));
    
    m_uiVertexBufferView.BufferLocation = m_uiVertexBuffer->GetGPUVirtualAddress();
    m_uiVertexBufferView.StrideInBytes = sizeof(Vertex);
    m_uiVertexBufferView.SizeInBytes = uiVertexBufferSize;
    
    for (auto& frame : m_constants) ReserveConstants(frame, 32768);
    return true;
}

void D3D12Adapter::ReserveConstants(FrameConstants& frame, size_t count) {
    if (count <= frame.capacity) return;
    // Each material layer needs its own constants. Earlier draws keep their original GPU addresses.
    const auto capacity = std::max(count, frame.capacity * 2);
    const auto desc = BufferDesc(capacity * sizeof(ObjectConstants));
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    ComPtr<ID3D12Resource> buffer;
    CheckHr(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer)), "Create frame constants");
    const D3D12_RANGE readRange{0, 0};
    void* data = nullptr;
    CheckHr(buffer->Map(0, &readRange, &data), "Map frame constants");
    if (frame.buffer) frame.retired.push_back(std::move(frame.buffer));
    frame.buffer = std::move(buffer);
    frame.data = static_cast<UINT8*>(data);
    frame.capacity = capacity;
}

void D3D12Adapter::UpdateConstantBuffer() {
    auto& frame = m_constants[m_frameIndex];
    ReserveConstants(frame, size_t(m_currentObjectIndex) + 1);
    const auto offset = m_currentObjectIndex * sizeof(ObjectConstants);
    if (!m_prepared) {
        XMMATRIX worldViewProj = m_modelMatrix * m_viewMatrix * m_projectionMatrix;
        XMStoreFloat4x4(&m_objectConstants.worldViewProj, XMMatrixTranspose(worldViewProj));
        XMStoreFloat4x4(&m_objectConstants.world, XMMatrixTranspose(m_modelMatrix));
        m_objectConstants.objectColor = m_currentColor;
        m_objectConstants.lighting = 0.0f;
        m_objectConstants.uvScale = 1.0f;
        m_objectConstants.useVertexColor = 1.0f;
        m_objectConstants.tint = {1, 1, 1, 1};
    }
    m_prepared = false;
    
    // Копируем в правильный offset
    memcpy(frame.data + offset, &m_objectConstants, sizeof(ObjectConstants));
    const auto address = frame.buffer->GetGPUVirtualAddress() + offset;
    m_commandList->SetGraphicsRootConstantBufferView(0, address);
    m_commandList->SetGraphicsRootShaderResourceView(2, address);
    // Увеличиваем индекс для следующего объекта
    ++m_currentObjectIndex;
}

void D3D12Adapter::BeginFrame() {
    ZoneScopedN("Render.BeginFrame");
    m_frameAssets[m_frameIndex].clear(); // This frame slot's fence was waited in MoveToNextFrame.
    m_constants[m_frameIndex].retired.clear();
    RetireUploads();
    // Сбрасываем счетчик объектов в начале кадра
    m_currentObjectIndex = 0;
    m_stencilRef = 0;
    
    CheckHr(m_commandAllocators[m_frameIndex]->Reset(), "Reset allocator");
    CheckHr(m_commandList->Reset(m_commandAllocators[m_frameIndex].Get(), m_defaultPipeline), "Reset command list");
    m_boundPipeline = m_defaultPipeline;
    m_pipelineSwitches = 0;
    m_recording = true; m_prepared = false;
    m_boundTextures = {}; // Root tables must be recorded again after a command-list reset.
    
    m_collectDraws = false;
    ResetViewportRect();

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = m_renderTargets[m_frameIndex].Get();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    
    m_commandList->ResourceBarrier(1, &barrier);
    
    SetSceneState(m_commandList.Get());
    auto rtvHandle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtvHandle.ptr += m_frameIndex * m_rtvDescriptorSize;
    const auto dsvHandle = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    PIXBeginEvent(m_commandList.Get(), PIX_COLOR_DEFAULT, "Scene");
    m_commandList->ClearRenderTargetView(rtvHandle, m_clearColor, 0, nullptr);
    m_commandList->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 
        1.0f, 0, 0, nullptr);
    BindTextures({});
    m_commandList->SetGraphicsRoot32BitConstants(3, SurfaceWords, &m_surface, 0);
}

void D3D12Adapter::EndFrame() {
    ZoneScopedN("Render.EndFrame");
    PIXEndEvent(m_commandList.Get());
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = m_renderTargets[m_frameIndex].Get();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    
    m_commandList->ResourceBarrier(1, &barrier);
    CheckHr(m_commandList->Close(), "Close command list"); m_recording = false;
    
    ID3D12CommandList* ppCommandLists[] = { m_commandList.Get() };
    m_commandQueue->ExecuteCommandLists(_countof(ppCommandLists), ppCommandLists);
    
    const UINT64 fenceValue = m_nextFenceValue++;
    CheckHr(m_commandQueue->Signal(m_fence.Get(), fenceValue), "Signal frame fence");
    m_fenceValues[m_frameIndex] = fenceValue;
    FinishUploads(fenceValue);
    if (!m_swapChain) {
        WaitForGpu();
        return;
    }
    CheckHr(m_swapChain->Present(m_vsync ? 1 : 0, 0), "Present");
    
    MoveToNextFrame();
}

void D3D12Adapter::Clear(float r, float g, float b, float a) {
    m_clearColor[0] = r;
    m_clearColor[1] = g;
    m_clearColor[2] = b;
    m_clearColor[3] = a;
    
    // Clear теперь только устанавливает цвет, сам clear происходит в BeginFrame
}

void D3D12Adapter::Resize(int width, int height) {
    if (width <= 0 || height <= 0 || (width == m_width && height == m_height)) return;
    WaitForGpu();
    for (auto& target : m_renderTargets) target.Reset();
    m_depthStencil.Reset();
    CheckHr(m_swapChain->ResizeBuffers(FrameCount, width, height, DXGI_FORMAT_R8G8B8A8_UNORM, 0), "Resize swap chain");
    m_width = width;
    m_height = height;
    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
    for (auto& fence : m_fenceValues) fence = 0;
    if (!CreateRenderTargets() || !CreateDepthStencil()) throw std::runtime_error("Could not recreate resized frame buffers");
}

void D3D12Adapter::SetModelMatrix(const XMMATRIX& model) {
    if (m_recording) ResetMaterialBinding();
    m_modelMatrix = model;
}

void D3D12Adapter::SetViewMatrix(const XMMATRIX& view) {
    m_viewMatrix = view;
    XMStoreFloat3(&m_cameraEye, XMMatrixInverse(nullptr, view).r[3]);
    m_surface.eye = m_cameraEye;
}

void D3D12Adapter::SetProjectionMatrix(const XMMATRIX& projection) {
    m_projectionMatrix = projection;
}

void D3D12Adapter::SetColor(float r, float g, float b, float a) {
    m_currentColor = XMFLOAT4(r, g, b, a);
}

void D3D12Adapter::SetViewportRect(float x, float y, float width, float height) {
    const float minSize = 1.0f;
    const float maxLeft = (std::max)(0.0f, static_cast<float>(m_width) - minSize);
    const float maxTop = (std::max)(0.0f, static_cast<float>(m_height) - minSize);
    const float left = (std::min)(maxLeft, (std::max)(0.0f, x));
    const float top = (std::min)(maxTop, (std::max)(0.0f, y));
    const float right = (std::min)(static_cast<float>(m_width), left + (std::max)(minSize, width));
    const float bottom = (std::min)(static_cast<float>(m_height), top + (std::max)(minSize, height));

    m_viewport.TopLeftX = left;
    m_viewport.TopLeftY = top;
    m_viewport.Width = (std::max)(minSize, right - left);
    m_viewport.Height = (std::max)(minSize, bottom - top);
    m_viewport.MinDepth = 0.0f;
    m_viewport.MaxDepth = 1.0f;

    m_scissorRect.left = static_cast<LONG>(left);
    m_scissorRect.top = static_cast<LONG>(top);
    m_scissorRect.right = static_cast<LONG>(right);
    m_scissorRect.bottom = static_cast<LONG>(bottom);

    if (m_commandList) {
        m_commandList->RSSetViewports(1, &m_viewport);
        m_commandList->RSSetScissorRects(1, &m_scissorRect);
    }
}

void D3D12Adapter::ResetViewportRect() {
    m_viewport.TopLeftX = 0.0f;
    m_viewport.TopLeftY = 0.0f;
    m_viewport.Width = static_cast<float>(m_width);
    m_viewport.Height = static_cast<float>(m_height);
    m_viewport.MinDepth = 0.0f;
    m_viewport.MaxDepth = 1.0f;

    m_scissorRect.left = 0;
    m_scissorRect.top = 0;
    m_scissorRect.right = m_width;
    m_scissorRect.bottom = m_height;

    if (m_commandList) {
        m_commandList->RSSetViewports(1, &m_viewport);
        m_commandList->RSSetScissorRects(1, &m_scissorRect);
    }
}

void D3D12Adapter::DrawTriangle() {
    UpdateConstantBuffer();
    
    m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_commandList->IASetVertexBuffers(0, 1, &m_triangleVertexBufferView);
    m_commandList->DrawInstanced(3, 1, 0, 0);
}

void D3D12Adapter::DrawQuad() {
    UpdateConstantBuffer();
    
    m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_commandList->IASetVertexBuffers(0, 1, &m_quadVertexBufferView);
    m_commandList->DrawInstanced(6, 1, 0, 0);
}

void D3D12Adapter::DrawCube() {
    UpdateConstantBuffer();
    
    m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_commandList->IASetVertexBuffers(0, 1, &m_cubeVertexBufferView);
    m_commandList->DrawInstanced(static_cast<UINT>(std::size(PrimitiveGeometry::CubeIndices)), 1, 0, 0);
}

void D3D12Adapter::SetObjectTransform(float x, float y, float scale, float rotation) {
    XMMATRIX scaleMatrix = XMMatrixScaling(scale, scale, 1.0f);
    XMMATRIX rotationMatrix = XMMatrixRotationZ(rotation);
    XMMATRIX translationMatrix = XMMatrixTranslation(x, y, 0.0f);
    
    SetModelMatrix(scaleMatrix * rotationMatrix * translationMatrix);
}

void D3D12Adapter::WaitForGpu() {
    if (!m_commandQueue || !m_fence || !m_fenceEvent) {
        return;
    }

    ZoneScopedN("Render.GpuFlushWait");
    const UINT64 fence = m_nextFenceValue++;
    CheckHr(m_commandQueue->Signal(m_fence.Get(), fence), "Signal GPU flush fence");
    const auto completed = m_fence->GetCompletedValue();
    if (completed == (std::numeric_limits<UINT64>::max)()) throw std::runtime_error("D3D12 device removed during GPU flush");
    if (completed < fence) {
        CheckHr(m_fence->SetEventOnCompletion(fence, m_fenceEvent), "Set GPU flush event");
        if (WaitForSingleObject(m_fenceEvent, 10000) != WAIT_OBJECT_0) throw std::runtime_error("GPU flush fence timed out");
        if (m_fence->GetCompletedValue() == (std::numeric_limits<UINT64>::max)()) throw std::runtime_error("D3D12 device removed during GPU flush");
    }
}

void D3D12Adapter::MoveToNextFrame() {
    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
    const auto completed = m_fence->GetCompletedValue();
    if (completed == (std::numeric_limits<UINT64>::max)()) throw std::runtime_error("D3D12 device removed during rendering");
    if (completed < m_fenceValues[m_frameIndex]) {
        ZoneScopedN("Render.GpuFrameWait");
        CheckHr(m_fence->SetEventOnCompletion(m_fenceValues[m_frameIndex], m_fenceEvent), "Wait frame fence");
        if (WaitForSingleObject(m_fenceEvent, 10000) != WAIT_OBJECT_0) throw std::runtime_error("GPU frame fence timed out");
        if (m_fence->GetCompletedValue() == (std::numeric_limits<UINT64>::max)()) throw std::runtime_error("D3D12 device removed during frame wait");
    }
}

void D3D12Adapter::DrawUIRect(float x, float y, float width, float height, float r, float g, float b, float a) {
    Vertex rectVertices[6] = {
        { XMFLOAT3(x, y, 0.0f), XMFLOAT4(r, g, b, a) },
        { XMFLOAT3(x + width, y, 0.0f), XMFLOAT4(r, g, b, a) },
        { XMFLOAT3(x, y - height, 0.0f), XMFLOAT4(r, g, b, a) },
        { XMFLOAT3(x + width, y, 0.0f), XMFLOAT4(r, g, b, a) },
        { XMFLOAT3(x + width, y - height, 0.0f), XMFLOAT4(r, g, b, a) },
        { XMFLOAT3(x, y - height, 0.0f), XMFLOAT4(r, g, b, a) }
    };
    
    memcpy(m_uiVertexDataBegin, rectVertices, sizeof(rectVertices));
    
    XMMATRIX identityMatrix = XMMatrixIdentity();
    m_modelMatrix = identityMatrix;
    ResetMaterialBinding();
    UpdateConstantBuffer();
    
    m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_commandList->IASetVertexBuffers(0, 1, &m_uiVertexBufferView);
    m_commandList->DrawInstanced(6, 1, 0, 0);
}

UINT D3D12Adapter::GetCurrentObjectIndex() const {
    return m_currentObjectIndex;
}

Matrix4 D3D12Adapter::GetViewProjection() const {
    XMFLOAT4X4 matrix;
    XMStoreFloat4x4(&matrix, m_viewMatrix * m_projectionMatrix);
    Matrix4 result;
    static_assert(sizeof(result) == sizeof(matrix), "Matrix layout mismatch");
    std::memcpy(result.data(), &matrix, sizeof(matrix)); return result;
}

const std::vector<ShaderParameter>& D3D12Adapter::Parameters(const PipelineKey& key) {
    return GetPipeline(key).parameters;
}

bool D3D12Adapter::HasSurfaceInputs(const PipelineKey& key) {
    return GetPipeline(key).surfaceInputs;
}

size_t D3D12Adapter::PipelineCount() const {
    return std::count_if(m_pipelines.begin(), m_pipelines.end(),
        [](const auto& entry) { return entry.second.state.Get() != nullptr; });
}

void D3D12Adapter::ClearMaterialPipelines() {
    // Called during editor update, before the next command list starts recording.
    WaitForGpu();
    for (auto it = m_pipelines.begin(); it != m_pipelines.end();) {
        if (it->second.state.Get() == m_defaultPipeline) ++it;
        else it = m_pipelines.erase(it);
    }
    m_boundPipeline = nullptr;
}

void D3D12Adapter::ResetMaterialBinding() {
    m_prepared = false;
    if (m_boundPipeline != m_defaultPipeline) {
        m_commandList->SetPipelineState(m_defaultPipeline);
        m_boundPipeline = m_defaultPipeline;
        ++m_pipelineSwitches;
    }
    m_surface = {};
    m_surface.eye = m_cameraEye;
    BindTextures({});
    if (!m_collectDraws) m_commandList->SetGraphicsRoot32BitConstants(3, SurfaceWords, &m_surface, 0);
}

const std::string& D3D12Adapter::BindMaterial(const PreparedObject& object, const Material& material,
    const MaterialTextures& textures, float layerOpacity) {
    const auto& pipeline = GetPipeline(material.pipeline);
    m_boundPass = pipeline.state ? material.pipeline.pass : PipelineKey::Pass::Single;
    auto* state = pipeline.state ? pipeline.state.Get() : m_defaultPipeline;
    if (state != m_boundPipeline) {
        if (!m_collectDraws) m_commandList->SetPipelineState(state);
        m_boundPipeline = state;
        ++m_pipelineSwitches;
    }
    if (pipeline.state) BindTextures(textures);
    else BindTextures({});
    ZoneScopedN("Material.Bind");
    SetObject(object);
    m_objectConstants.objectColor = pipeline.state ? XMFLOAT4(object.color.data()) : XMFLOAT4(1, 0.2f, 0.8f, 1);
    m_objectConstants.lighting = pipeline.state ? material.lighting : 1.0f;
    m_objectConstants.uvScale = pipeline.state ? material.uvScale : 1.0f;
    m_objectConstants.useVertexColor = material.useVertexColor && !textures.albedo &&
        material.pipeline.pass != PipelineKey::Pass::Overlay ? 1.0f : 0.0f;
    m_objectConstants.tint = pipeline.state ? XMFLOAT4(material.tint.data()) : XMFLOAT4(1, 1, 1, 1);
    m_surface.metallic = material.metallic;
    m_surface.roughness = material.roughness;
    m_surface.normalStrength = material.normalStrength;
    m_surface.ambientOcclusion = material.ambientOcclusion;
    m_surface.emissiveColor = XMFLOAT3(material.emissiveColor.data());
    m_surface.opacity = material.opacity;
    m_surface.opacityCutoff = material.opacityCutoff;
    m_surface.blendMode = static_cast<UINT>(material.pipeline.blendMode);
    m_surface.layerOpacity = layerOpacity;
    m_surface.isLayer = material.pipeline.pass == PipelineKey::Pass::Overlay;
    if (!pipeline.surfaceInputs) m_objectConstants.tint.w *= material.opacity * layerOpacity;
    for (const auto& param : pipeline.parameters) {
        const auto value = material.scalars.find(param.name);
        m_objectConstants.custom[(param.offset - offsetof(ObjectConstants, custom)) / 4] =
            value == material.scalars.end() ? param.initial : value->second;
    }
    m_prepared = true;
    return pipeline.error;
}

void D3D12Adapter::SetObject(const PreparedObject& object) {
    XMFLOAT4X4 matrix;
    std::memcpy(&matrix, object.worldViewProjection.data(), sizeof(matrix));
    XMStoreFloat4x4(&m_objectConstants.worldViewProj, XMMatrixTranspose(XMLoadFloat4x4(&matrix)));
    std::memcpy(&matrix, object.world.data(), sizeof(matrix));
    XMStoreFloat4x4(&m_objectConstants.world, XMMatrixTranspose(XMLoadFloat4x4(&matrix)));
    m_objectConstants.objectColor = XMFLOAT4(object.color.data());
}

void D3D12Adapter::SetSceneState(ID3D12GraphicsCommandList* list) const {
    list->SetGraphicsRootSignature(m_rootSignature.Get());
    ID3D12DescriptorHeap* heaps[] = {m_textureHeap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->RSSetViewports(1, &m_viewport);
    list->RSSetScissorRects(1, &m_scissorRect);
    auto rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += m_frameIndex * m_rtvDescriptorSize;
    const auto dsv = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

void D3D12Adapter::BeginMaterialPreview(D3D12_CPU_DESCRIPTOR_HANDLE srv, const XMFLOAT3& eye) {
    ZoneScopedN("Render.MaterialPreview");
    m_surface.eye = eye;
    auto rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += FrameCount * m_rtvDescriptorSize;
    auto dsv = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();
    dsv.ptr += m_dsvDescriptorSize;
    constexpr float background[] = {0.105f, 0.125f, 0.15f, 1.0f};
    if (!m_previewColor) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = desc.Height = PreviewSize;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = desc.Format;
        std::copy_n(background, 4, clear.Color);
        CheckHr(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear, IID_PPV_ARGS(&m_previewColor)), "Create preview color");
        m_device->CreateRenderTargetView(m_previewColor.Get(), nullptr, rtv);
        m_device->CreateShaderResourceView(m_previewColor.Get(), nullptr, srv);

        desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        clear.Format = desc.Format;
        clear.DepthStencil = {1.0f, 0};
        CheckHr(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, IID_PPV_ARGS(&m_previewDepth)), "Create preview depth");
        m_device->CreateDepthStencilView(m_previewDepth.Get(), nullptr, dsv);
    }

    PIXBeginEvent(m_commandList.Get(), PIX_COLOR_DEFAULT, "Material preview");
    TransitionPreview(m_commandList.Get(), m_previewColor.Get(),
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_VIEWPORT viewport{0, 0, PreviewSize, PreviewSize, 0, 1};
    const D3D12_RECT rect{0, 0, PreviewSize, PreviewSize};
    m_commandList->RSSetViewports(1, &viewport);
    m_commandList->RSSetScissorRects(1, &rect);
    m_commandList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    m_commandList->ClearRenderTargetView(rtv, background, 0, nullptr);
    m_stencilRef = 0;
    m_commandList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
}

void D3D12Adapter::EndMaterialPreview() {
    m_surface.eye = m_cameraEye;
    TransitionPreview(m_commandList.Get(), m_previewColor.Get(),
        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    PIXEndEvent(m_commandList.Get());
    // ImGui submits a detached window before EndFrame. Queue its texture first.
    ID3D12CommandList* lists[] = {m_commandList.Get()};
    SubmitSceneLists(1, lists);
}

void D3D12Adapter::SubmitSceneLists(UINT count, ID3D12CommandList* const* lists) {
    // The allocator stays alive until the frame fence. Only the list is reset for UI.
    PIXEndEvent(m_commandList.Get());
    CheckHr(m_commandList->Close(), "Close scene commands");
    m_commandQueue->ExecuteCommandLists(count, lists);
    CheckHr(m_commandList->Reset(m_commandAllocators[m_frameIndex].Get(), m_defaultPipeline), "Reset UI list");
    SetSceneState(m_commandList.Get());
    PIXBeginEvent(m_commandList.Get(), PIX_COLOR_DEFAULT, "UI");
    m_boundPipeline = nullptr;
    m_boundTextures = {};
}

void D3D12Adapter::RecordGeometry(ID3D12GraphicsCommandList* list, const DrawPacket& draw) const {
    if (draw.instances > 1) PIXSetMarker(list, PIX_COLOR_DEFAULT, "Instanced");
    if (draw.clearStencil) {
        list->ClearDepthStencilView(m_dsvHeap->GetCPUDescriptorHandleForHeapStart(),
            D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
    }
    if (draw.stencilRef) list->OMSetStencilRef(draw.stencilRef);
    list->SetGraphicsRootConstantBufferView(0, draw.constants);
    list->SetGraphicsRootShaderResourceView(2, draw.constants);
    list->SetGraphicsRoot32BitConstants(3, SurfaceWords, &draw.surface, 0);
    list->IASetVertexBuffers(0, 1, &draw.vertices);
    if (draw.indices.BufferLocation) {
        list->IASetIndexBuffer(&draw.indices);
        list->DrawIndexedInstanced(draw.count, draw.instances, 0, 0, 0);
    } else {
        list->DrawInstanced(draw.count, draw.instances, 0, 0);
    }
}

void D3D12Adapter::BeginParallelDraws() {
    m_draws.clear();
    m_collectDraws = true;
}

void D3D12Adapter::EndParallelDraws(JobSystem& jobs) {
    ZoneScopedN("Render.ParallelRecording");
    m_collectDraws = false;
    auto& lists = m_drawLists[m_frameIndex];
    const auto record = [&](ID3D12GraphicsCommandList* list, size_t first, size_t last) {
        ZoneScopedN("Render.RecordDraws");
        ID3D12PipelineState* state = nullptr;
        TextureHandles textures{};
        for (size_t i = first; i < last; ++i) {
            const auto& draw = m_draws[i];
            if (state != draw.pipeline) {
                state = draw.pipeline;
                list->SetPipelineState(state);
            }
            for (size_t slot = 0; slot < textures.size(); ++slot) {
                if (textures[slot].ptr == draw.textures[slot].ptr) continue;
                textures[slot] = draw.textures[slot];
                list->SetGraphicsRootDescriptorTable(TextureRoot(slot), textures[slot]);
            }
            RecordGeometry(list, draw);
        }
    };
    if (m_draws.size() < 2) {
        record(m_commandList.Get(), 0, m_draws.size());
    } else {
        JobGroup group;
        try {
            jobs.Dispatch(group, 2, 1, [&](size_t index, size_t) {
                auto& worker = lists[index];
                CheckHr(worker.allocator->Reset(), "Reset draw allocator");
                auto* list = worker.commands.Get();
                CheckHr(list->Reset(worker.allocator.Get(), nullptr), "Reset draw list");
                SetSceneState(list);
                PIXBeginEvent(list, PIX_COLOR_DEFAULT, "Scene draws");
                record(list, index * m_draws.size() / 2, (index + 1) * m_draws.size() / 2);
                PIXEndEvent(list);
                CheckHr(list->Close(), "Close draw list");
            });
        } catch (...) {
            jobs.Wait(group);
            throw;
        }
        jobs.Wait(group);
        ID3D12CommandList* ordered[] = {m_commandList.Get(), lists[0].commands.Get(), lists[1].commands.Get()};
        SubmitSceneLists(3, ordered);
        return;
    }
    m_boundPipeline = nullptr;
    m_boundTextures = {};
}

void D3D12Adapter::DrawInstances(PrimitiveType primitive, const std::shared_ptr<GpuAsset>& mesh,
    const std::vector<PreparedObject>& objects) {
    if (objects.empty()) return;
    if (!m_prepared || !m_boundTextures.front().ptr || !m_boundPipeline)
        throw std::logic_error("BindMaterial must precede DrawInstances");
    if (objects.size() > UINT_MAX - m_currentObjectIndex)
        throw std::runtime_error("Too many objects for the DX12 frame buffer");
    ZoneScopedN("Render.Instances");
    DrawPacket draw{};
    draw.pipeline = m_boundPipeline;
    draw.textures = m_boundTextures;
    draw.surface = m_surface;
    draw.instances = static_cast<UINT>(objects.size());
    if (m_boundPass == PipelineKey::Pass::LayeredBase) {
        // Keep the clear in the ordered draw stream when the 8-bit references wrap.
        draw.clearStencil = m_stencilRef == D3D12_DEFAULT_STENCIL_READ_MASK;
        m_stencilRef = draw.clearStencil ? 1 : m_stencilRef + 1;
    }
    if (m_boundPass != PipelineKey::Pass::Single) draw.stencilRef = m_stencilRef;
    if (mesh) {
        const auto asset = std::dynamic_pointer_cast<D3DAsset>(mesh);
        if (!asset || asset->kind != ResourceKind::Mesh || !asset->IsReady()) return;
        m_frameAssets[m_frameIndex].push_back(asset);
        draw.vertices = asset->vb;
        draw.indices = asset->ib;
        draw.count = asset->indexCount;
    } else if (primitive == PrimitiveType::Cube) {
        draw.vertices = m_cubeVertexBufferView;
        draw.count = static_cast<UINT>(std::size(PrimitiveGeometry::CubeIndices));
    } else if (primitive == PrimitiveType::Quad) {
        draw.vertices = m_quadVertexBufferView;
        draw.count = 6;
    } else {
        draw.vertices = m_triangleVertexBufferView;
        draw.count = 3;
    }

    auto& frame = m_constants[m_frameIndex];
    ReserveConstants(frame, size_t(m_currentObjectIndex) + objects.size());
    const auto offset = m_currentObjectIndex * sizeof(ObjectConstants);
    draw.constants = frame.buffer->GetGPUVirtualAddress() + offset;
    for (size_t i = 0; i < objects.size(); ++i) {
        if (i) SetObject(objects[i]);
        std::memcpy(frame.data + offset + i * sizeof(ObjectConstants), &m_objectConstants, sizeof(ObjectConstants));
    }
    m_prepared = false;
    m_currentObjectIndex += draw.instances;
    if (m_collectDraws) m_draws.push_back(draw);
    else RecordGeometry(m_commandList.Get(), draw);
}

void D3D12Adapter::BindTextures(const MaterialTextures& textures) {
    m_surface.mapMask = 0;
    for (size_t slot = 0; slot < m_boundTextures.size(); ++slot) {
        const auto& texture = slot == 0 ? textures.albedo : textures.maps[slot - 1];
        auto* asset = dynamic_cast<D3DAsset*>(texture.get());
        const bool ready = asset && asset->kind == ResourceKind::Texture && asset->IsReady();
        if (!ready) asset = static_cast<D3DAsset*>(m_whiteTexture.get());
        else if (slot != 0) m_surface.mapMask |= 1u << (slot - 1);
        if (!asset || m_boundTextures[slot].ptr == asset->srv.ptr) continue;
        m_boundTextures[slot] = asset->srv;
        if (!m_collectDraws) m_commandList->SetGraphicsRootDescriptorTable(TextureRoot(slot), asset->srv);
        if (ready) m_frameAssets[m_frameIndex].push_back(texture);
    }
}

void D3D12Adapter::DrawMesh(const std::shared_ptr<GpuAsset>& mesh) {
    const auto asset = std::dynamic_pointer_cast<D3DAsset>(mesh);
    if (!asset || asset->kind != ResourceKind::Mesh || !asset->IsReady()) return;
    UpdateConstantBuffer();
    m_frameAssets[m_frameIndex].push_back(asset);
    m_commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_commandList->IASetVertexBuffers(0, 1, &asset->vb);
    m_commandList->IASetIndexBuffer(&asset->ib);
    m_commandList->DrawIndexedInstanced(asset->indexCount, 1, 0, 0, 0);
}

std::shared_ptr<GpuAsset> D3D12Adapter::Upload(const AssetData& data) {
    ZoneScopedN("Render.RecordUpload");
    if (!m_recording) throw std::runtime_error("Resource pump must run inside a frame");
    auto asset = std::make_shared<D3DAsset>(); asset->fence = m_fence;
    auto create = [&](const D3D12_RESOURCE_DESC& desc, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
        ComPtr<ID3D12Resource> result;
        D3D12_HEAP_PROPERTIES heap{}; heap.Type = type;
        CheckHr(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&result)), "Create upload resource");
        return result;
    };
    const D3D12_RANGE readRange{0, 0};
    if (const auto* mesh = std::get_if<MeshData>(&data)) {
        asset->kind = ResourceKind::Mesh;
        static_assert(offsetof(AssetVertex, color) == 12 && offsetof(AssetVertex, uv) == 28, "Mesh input layout mismatch");
        const UINT64 vbBytes = mesh->vertices.size() * sizeof(AssetVertex), ibBytes = mesh->indices.size() * sizeof(uint32_t);
        asset->vertex = create(BufferDesc(vbBytes), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
        asset->index = create(BufferDesc(ibBytes), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
        auto vbUpload = create(BufferDesc(vbBytes), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto ibUpload = create(BufferDesc(ibBytes), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped = nullptr;
        CheckHr(vbUpload->Map(0, &readRange, &mapped), "Map vertex upload"); std::memcpy(mapped, mesh->vertices.data(), static_cast<size_t>(vbBytes)); vbUpload->Unmap(0, nullptr);
        CheckHr(ibUpload->Map(0, &readRange, &mapped), "Map index upload"); std::memcpy(mapped, mesh->indices.data(), static_cast<size_t>(ibBytes)); ibUpload->Unmap(0, nullptr);
        asset->uploads = {vbUpload, ibUpload};
        asset->vb = {asset->vertex->GetGPUVirtualAddress(), static_cast<UINT>(vbBytes), sizeof(AssetVertex)};
        asset->ib = {asset->index->GetGPUVirtualAddress(), static_cast<UINT>(ibBytes), DXGI_FORMAT_R32_UINT};
        asset->indexCount = static_cast<UINT>(mesh->indices.size());
        m_pendingUploads.push_back(asset); // Retain resources before command recording.
        m_commandList->CopyBufferRegion(asset->vertex.Get(), 0, vbUpload.Get(), 0, vbBytes);
        m_commandList->CopyBufferRegion(asset->index.Get(), 0, ibUpload.Get(), 0, ibBytes);
        D3D12_RESOURCE_BARRIER barriers[2]{};
        for (size_t i = 0; i < 2; ++i) {
            barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[i].Transition.pResource = i == 0 ? asset->vertex.Get() : asset->index.Get();
            barriers[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            barriers[i].Transition.StateAfter = i == 0 ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER : D3D12_RESOURCE_STATE_INDEX_BUFFER;
            barriers[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        }
        m_commandList->ResourceBarrier(2, barriers);
    } else {
        asset->kind = ResourceKind::Texture;
        const auto& texture = std::get<TextureData>(data);
        if (texture.mips.empty()) throw std::runtime_error("Texture has no mips");
        D3D12_RESOURCE_DESC desc{}; desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = texture.width; desc.Height = texture.height; desc.DepthOrArraySize = 1;
        desc.MipLevels = static_cast<UINT16>(texture.mips.size()); desc.Format = ToDxgi(texture.format); desc.SampleDesc.Count = 1;
        asset->texture = create(desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(texture.mips.size());
        std::vector<UINT> rows(texture.mips.size()); std::vector<UINT64> rowBytes(texture.mips.size()); UINT64 total = 0;
        m_device->GetCopyableFootprints(&desc, 0, desc.MipLevels, 0, footprints.data(), rows.data(), rowBytes.data(), &total);
        auto upload = create(BufferDesc(total), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        uint8_t* mapped = nullptr;
        CheckHr(upload->Map(0, &readRange, reinterpret_cast<void**>(&mapped)), "Map texture upload");
        for (size_t i = 0; i < texture.mips.size(); ++i) {
            const auto& mip = texture.mips[i];
            if (rows[i] != mip.rows || rowBytes[i] != mip.rowBytes) { upload->Unmap(0, nullptr); throw std::runtime_error("Invalid texture footprint"); }
            for (size_t row = 0; row < mip.rows; ++row) std::memcpy(mapped + footprints[i].Offset + row * footprints[i].Footprint.RowPitch,
                texture.bytes.data() + mip.offset + row * mip.rowBytes, mip.rowBytes);
        }
        upload->Unmap(0, nullptr); asset->uploads.push_back(upload);
        asset->descriptor = m_textureDescriptors->Allocate(); asset->pool = m_textureDescriptors;
        auto cpu = m_textureHeap->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += size_t(asset->descriptor) * m_cbvDescriptorSize;
        asset->srv = m_textureHeap->GetGPUDescriptorHandleForHeapStart(); asset->srv.ptr += size_t(asset->descriptor) * m_cbvDescriptorSize;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.Format = desc.Format; srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels = desc.MipLevels;
        m_device->CreateShaderResourceView(asset->texture.Get(), &srv, cpu);
        m_pendingUploads.push_back(asset);
        for (UINT i = 0; i < desc.MipLevels; ++i) {
            D3D12_TEXTURE_COPY_LOCATION destination{}; destination.pResource = asset->texture.Get();
            destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; destination.SubresourceIndex = i;
            D3D12_TEXTURE_COPY_LOCATION source{}; source.pResource = upload.Get(); source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; source.PlacedFootprint = footprints[i];
            m_commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        }
        D3D12_RESOURCE_BARRIER barrier{}; barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = asset->texture.Get(); barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; m_commandList->ResourceBarrier(1, &barrier);
    }
    return asset;
}

void D3D12Adapter::FinishUploads(UINT64 fenceValue) {
    for (auto& asset : m_pendingUploads) { asset->readyFence = fenceValue; m_uploads.push_back(std::move(asset)); }
    m_pendingUploads.clear();
}
void D3D12Adapter::RetireUploads() {
    m_uploads.erase(std::remove_if(m_uploads.begin(), m_uploads.end(), [](const auto& asset) {
        if (!asset->IsReady()) return false;
        asset->uploads.clear(); return true;
    }), m_uploads.end());
}
bool D3D12Adapter::CreateFallbackTexture() {
    try {
        CheckHr(m_commandAllocators[m_frameIndex]->Reset(), "Reset fallback allocator");
        CheckHr(m_commandList->Reset(m_commandAllocators[m_frameIndex].Get(), nullptr), "Reset fallback commands");
        m_recording = true;
        TextureData white; white.width = white.height = 1; white.bytes = {255, 255, 255, 255}; white.mips.push_back({1,1,0,4,1});
        m_whiteTexture = Upload(white);
        CheckHr(m_commandList->Close(), "Close fallback commands"); m_recording = false;
        ID3D12CommandList* commands[] = {m_commandList.Get()}; m_commandQueue->ExecuteCommandLists(1, commands);
        const UINT64 fence = m_nextFenceValue++; CheckHr(m_commandQueue->Signal(m_fence.Get(), fence), "Signal fallback upload");
        FinishUploads(fence); WaitForGpu(); RetireUploads();
        return m_whiteTexture->IsReady();
    } catch (const std::exception& e) { LOG_ERROR(e.what()); m_recording = false; return false; }
}

void D3D12Adapter::RunRenderTest() {
    constexpr int size = 128;
    D3D12Adapter renderer;
    renderer.Clear(0, 0, 0, 1);
    if (!renderer.Initialize(nullptr, size, size)) throw std::runtime_error("Offscreen initialization failed");
    renderer.SetViewMatrix(XMMatrixIdentity());
    renderer.SetProjectionMatrix(XMMatrixIdentity());
    World scene;
    JobSystem jobs({2, 1});
    RenderSystem system(&renderer, &jobs);
    const auto directory = LocateRenderAssets() / "Materials";
    const auto unlit = (directory / "Unlit.mat").u8string();
    MeshRenderer glass;
    glass.materialAssetPath = (directory / "Glass.mat").u8string();
    const auto values = system.EditableMaterial(glass);
    const auto rimWidth = values.scalars.find("RimWidth");
    if (rimWidth == values.scalars.end() || std::abs(rimWidth->second - 0.15f) > 0.0001f)
        throw std::runtime_error("RimWidth reflection failed for " + glass.materialAssetPath);

    const auto addQuad = [](World& world, float x, float depth, const XMFLOAT4& color, const std::string& material) -> MeshRenderer& {
        const auto id = world.CreateEntity();
        Transform transform;
        transform.position = {x, 0, depth};
        world.AddComponent(id, transform);
        MeshRenderer mesh(PrimitiveType::Quad, color);
        mesh.materialAssetPath = material;
        return *world.AddComponent(id, mesh);
    };
    addQuad(scene, -0.5f, 0.5f, {1, 0, 0, 1}, unlit);
    addQuad(scene, 0.5f, 0.5f, {0, 1, 0, 1}, unlit);
    addQuad(scene, 3.0f, 0.5f, {0, 1, 0, 1}, unlit);

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    const auto desc = BufferDesc(size * size * 4);
    constexpr D3D12_SUBRESOURCE_FOOTPRINT footprint{DXGI_FORMAT_R8G8B8A8_UNORM, size, size, 1, size * 4};
    ComPtr<ID3D12Resource> buffer;
    CheckHr(renderer.m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)), "Test readback");

    std::array<uint8_t, size * size * 4> pixels{};
    const auto renderToPixels = [&](World& world) {
        renderer.BeginFrame();
        system.Update(&world, 0);
        auto* list = renderer.m_commandList.Get();
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = renderer.m_renderTargets[0].Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = barrier.Transition.pResource;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = buffer.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = footprint;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
        renderer.EndFrame();
        void* mapped = nullptr;
        CheckHr(buffer->Map(0, nullptr, &mapped), "Read pixels");
        std::memcpy(pixels.data(), mapped, pixels.size());
        const D3D12_RANGE written{0, 0};
        buffer->Unmap(0, &written);
    };

    // The last pass exercises the reflected shader and local overrides on the GPU.
    for (int pass = 0; pass < 4; ++pass) {
        if (pass == 2) {
            for (int i = 3; i < 512; ++i) addQuad(scene, 3.0f, 0.5f, {1, 1, 1, 1}, unlit);
        }
        if (pass == 3) {
            for (auto id : scene.GetAllEntities()) {
                auto* mesh = scene.GetComponent<MeshRenderer>(id);
                mesh->materialAssetPath = glass.materialAssetPath;
                auto& local = mesh->instance.emplace();
                local.tint = std::array<float, 4>{1, 1, 1, 1};
                local.lighting = 0.5f;
                local.scalars["RimWidth"] = 2.0f / 64;
            }
        }
        system.instancing = system.culling = pass == 1;
        renderToPixels(scene);
        constexpr size_t expectedDraws[] = {3, 1, 512, 512};
        if (system.drawCalls != expectedDraws[pass] || system.culled != (pass == 1 ? 1u : 0u))
            throw std::runtime_error("Unexpected draw or culling count");

        int mismatches = 0;
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const auto* pixel = pixels.data() + (y * size + x) * 4;
                const bool inside = y >= 32 && y < 96;
                // One pixel of rim, sampled halfway through smoothstep, adds 0.5 * 0.5 to RGB.
                const bool edge = inside && (y == 32 || y == 95 || x % 64 == 0 || x % 64 == 63);
                const int rim = pass == 3 && edge ? 64 : 0;
                const int expected[] = {inside && x < 64 ? 255 : rim, inside && x >= 64 ? 255 : rim, rim, 255};
                for (int c = 0; c < 4; ++c)
                    if (std::abs(int(pixel[c]) - expected[c]) > 1) ++mismatches;
            }
        }
        if (mismatches) throw std::runtime_error("Offscreen test pass " + std::to_string(pass) +
            " failed, channel mismatches: " + std::to_string(mismatches));
    }

    const auto checkBlend = [&](World& world, const std::array<int, 4>& expected) {
        renderToPixels(world);
        const auto* center = pixels.data() + (size / 2 * size + size / 2) * 4;
        for (int c = 0; c < 4; ++c) {
            if (std::abs(int(center[c]) - expected[c]) > 1)
                throw std::runtime_error("Offscreen blend mismatch on channel " + std::to_string(c) +
                    ", expected " + std::to_string(expected[c]) + ", got " + std::to_string(center[c]));
        }
    };

    // A red pane in front of a green pane and an opaque blue background.
    constexpr float depths[] = {0.75f, 0.5f, 0.25f};
    const XMFLOAT4 colors[] = {{0, 0, 1, 1}, {0, 1, 0, 0.5f}, {1, 0, 0, 0.5f}};
    for (const auto& order : {std::array{0, 1, 2}, std::array{2, 0, 1}}) {
        World layers;
        for (const int index : order) {
            auto& mesh = addQuad(layers, 0, depths[index], colors[index], index ? glass.materialAssetPath : unlit);
            if (index) {
                auto& overrides = mesh.instance.emplace();
                overrides.tint = std::array<float, 4>{1, 1, 1, 1};
                overrides.lighting = 0.0f;
            }
        }
        checkBlend(layers, {128, 64, 64, 255});
    }

    // The same mesh must accept overlays at the exact depth written by its base.
    World stacked;
    auto& surface = addQuad(stacked, 0, 0.5f, {1, 1, 1, 1}, unlit);
    surface.instance.emplace().tint = std::array<float, 4>{0, 0, 1, 1};
    surface.layers = {{unlit}, {glass.materialAssetPath}};
    surface.layers[0].instance.emplace().tint = std::array<float, 4>{0, 1, 0, 1};
    auto& red = surface.layers[1].instance.emplace();
    red.tint = std::array<float, 4>{1, 0, 0, 1};
    red.lighting = 0.0f;
    checkBlend(stacked, {128, 64, 64, 255});
    std::swap(surface.layers[0], surface.layers[1]);
    checkBlend(stacked, {64, 128, 64, 255});
    surface.layers[0].opacity = 0;
    checkBlend(stacked, {0, 128, 128, 255});
    if (system.drawCalls != 2 || system.GetLastRenderedCount() != 1)
        throw std::runtime_error("Unexpected layered draw count");
    auto& hidden = addQuad(stacked, 0, 0.5f, {1, 1, 1, 1}, unlit);
    hidden.layers.push_back({unlit});
    checkBlend(stacked, {0, 128, 128, 255});

    // Built-in instances also work on meshes without a material asset.
    World modes;
    auto& instance = addQuad(modes, 0, 0.5f, {1, 1, 1, 1}, "").instance.emplace();
    instance.tint = std::array<float, 4>{0, 0, 0, 1};
    instance.lighting = 0.0f;
    instance.emissiveColor = std::array<float, 3>{1, 0, 0};
    instance.opacity = 0.25f;
    checkBlend(modes, {255, 0, 0, 255});
    instance.blendMode = BlendMode::Masked;
    checkBlend(modes, {0, 0, 0, 255});
    instance.opacityCutoff = 0.2f;
    checkBlend(modes, {255, 0, 0, 255});
    instance.blendMode = BlendMode::Translucent;
    checkBlend(modes, {64, 0, 0, 255});
}
