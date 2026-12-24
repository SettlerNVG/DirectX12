#pragma once

#include "../Jobs/JobSystem.h"
#include <array>
#include <cstdint>
#include <vector>

using Matrix4 = std::array<float, 16>;
struct RenderSnapshot {
    uint32_t entity = 0;
    std::array<float, 3> position{}, rotation{}, scale{1, 1, 1};
    std::array<float, 4> color{1, 1, 1, 1};
    int32_t parent = -1;
    bool visible = false;
};
struct PreparedObject { Matrix4 world{}, worldViewProjection{}; std::array<float, 4> color{}; };
bool OutsideFrustum(const Matrix4& wvp, const std::array<float, 3>& minimum, const std::array<float, 3>& maximum);
struct RenderPreparationStats { double hierarchyMs = 0, matricesMs = 0, totalMs = 0; };
Matrix4 IdentityMatrix();
Matrix4 MultiplyMatrix(const Matrix4& left, const Matrix4& right);
std::vector<std::vector<size_t>> BuildHierarchyLevels(const std::vector<RenderSnapshot>& snapshot);
RenderPreparationStats PrepareRenderObjects(const std::vector<RenderSnapshot>& snapshot, const Matrix4& viewProjection,
    std::vector<PreparedObject>& output, JobSystem* jobs, bool parallel, size_t grain = 512);
