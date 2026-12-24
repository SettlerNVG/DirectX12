#pragma once

#include <array>
#include <cstdint>

namespace PrimitiveGeometry {
using Position = std::array<float, 3>;

inline constexpr Position Triangle[] = {
    {0.0f, 0.5f, 0.0f}, {0.5f, -0.5f, 0.0f}, {-0.5f, -0.5f, 0.0f}
};

inline constexpr Position Quad[] = {
    {-0.5f, 0.5f, 0.0f}, {0.5f, 0.5f, 0.0f}, {-0.5f, -0.5f, 0.0f},
    {0.5f, 0.5f, 0.0f}, {0.5f, -0.5f, 0.0f}, {-0.5f, -0.5f, 0.0f}
};

inline constexpr Position Cube[] = {
    {-0.5f, -0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}, {0.5f, -0.5f, -0.5f},
    {-0.5f, -0.5f,  0.5f}, {-0.5f, 0.5f,  0.5f}, {0.5f, 0.5f,  0.5f}, {0.5f, -0.5f,  0.5f}
};
inline constexpr uint16_t CubeIndices[] = {
    0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6,
    4, 5, 1, 4, 1, 0, 3, 2, 6, 3, 6, 7,
    1, 5, 6, 1, 6, 2, 4, 0, 3, 4, 3, 7
};
}
