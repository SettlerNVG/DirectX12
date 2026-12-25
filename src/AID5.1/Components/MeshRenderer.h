#pragma once

#include <DirectXMath.h>
#include "../Rendering/Material.h"
#include <string>
#include "../Resources/AssetData.h"

// Типы примитивов для отрисовки
enum class PrimitiveType {
    Triangle,
    Quad,
    Cube
};

// Компонент для отрисовки меша
struct MeshRenderer {
    PrimitiveType primitiveType;
    DirectX::XMFLOAT4 color;  // RGBA цвет
    bool visible;
    std::string meshAssetPath;
    std::string textureAssetPath;
    std::string shaderAssetPath;
    std::string materialAssetPath;
    std::optional<MaterialOverrides> instance;
    std::vector<MaterialLayer> layers;
    ResourceHandle meshResource, textureResource;
    std::string requestedMeshPath, requestedTexturePath;
    uint64_t textureRevision = 0;
    
    MeshRenderer()
        : primitiveType(PrimitiveType::Triangle)
        , color(1.0f, 1.0f, 1.0f, 1.0f)
        , visible(true) {
    }
    
    MeshRenderer(PrimitiveType type, const DirectX::XMFLOAT4& col)
        : primitiveType(type)
        , color(col)
        , visible(true) {
    }
};
