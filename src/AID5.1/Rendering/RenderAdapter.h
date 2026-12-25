#pragma once

#include <Windows.h>
#include <DirectXMath.h>
#include "../Resources/AssetData.h"
#include "RenderPreparation.h"
#include "Material.h"
#include "../Components/MeshRenderer.h"

struct MaterialTextures {
    std::shared_ptr<GpuAsset> albedo;
    std::array<std::shared_ptr<GpuAsset>, SurfaceMapCount> maps;
};

// Интерфейс адаптера рендеринга (расширенный для ECS)
class RenderAdapter {
public:
    virtual ~RenderAdapter() = default;
    
    virtual bool Initialize(HWND hwnd, int width, int height) = 0;
    virtual void Shutdown() = 0;
    
    virtual void BeginFrame() = 0;
    virtual void EndFrame() = 0;
    virtual void Resize(int width, int height) = 0;
    
    virtual void Clear(float r, float g, float b, float a) = 0;
    
    // Новые методы для ECS
    virtual void SetModelMatrix(const DirectX::XMMATRIX& model) = 0;
    virtual void SetViewMatrix(const DirectX::XMMATRIX& view) = 0;
    virtual void SetProjectionMatrix(const DirectX::XMMATRIX& projection) = 0;
    virtual void SetColor(float r, float g, float b, float a) = 0;
    virtual Matrix4 GetViewProjection() const = 0;
    virtual const std::string& BindMaterial(const PreparedObject& object, const Material& material,
        const MaterialTextures& textures, float layerOpacity = 1.0f) = 0;
    virtual bool HasSurfaceInputs(const PipelineKey& key) = 0;
    virtual const std::vector<ShaderParameter>& Parameters(const PipelineKey& key) = 0;
    virtual void BeginParallelDraws() {}
    virtual void EndParallelDraws(JobSystem&) {}
    virtual void DrawInstances(PrimitiveType primitive, const std::shared_ptr<GpuAsset>& mesh,
        const std::vector<PreparedObject>& objects) = 0;
    virtual void ResetMaterialBinding() = 0;
    virtual void ClearMaterialPipelines() = 0;
    virtual size_t PipelineCount() const = 0;
    virtual size_t PipelineSwitches() const = 0;
    virtual void DrawMesh(const std::shared_ptr<GpuAsset>& mesh) = 0;
    virtual void SetVSync(bool enabled) = 0;
    virtual void FlushGpu() = 0;
    virtual void SetViewportRect(float x, float y, float width, float height) = 0;
    virtual void ResetViewportRect() = 0;
    
    // Отрисовка примитивов
    virtual void DrawTriangle() = 0;
    virtual void DrawQuad() = 0;
    virtual void DrawCube() = 0;
    
    // Старые методы для совместимости
    virtual void SetObjectTransform(float x, float y, float scale, float rotation) = 0;
    
    // UI методы
    virtual void DrawUIRect(float x, float y, float width, float height, float r, float g, float b, float a) = 0;
};
