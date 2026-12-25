#include "RenderPreparation.h"
#include "../Profiling/Profiler.h"
#include <chrono>
#include <cmath>
#include <stdexcept>

namespace {
using Clock = std::chrono::steady_clock;
double Elapsed(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }
Matrix4 LocalMatrix(const RenderSnapshot& object) {
    const float cx = std::cos(object.rotation[0]), sx = std::sin(object.rotation[0]);
    const float cy = std::cos(object.rotation[1]), sy = std::sin(object.rotation[1]);
    const float cz = std::cos(object.rotation[2]), sz = std::sin(object.rotation[2]);
    const Matrix4 rx{1,0,0,0, 0,cx,sx,0, 0,-sx,cx,0, 0,0,0,1};
    const Matrix4 ry{cy,0,-sy,0, 0,1,0,0, sy,0,cy,0, 0,0,0,1};
    const Matrix4 rz{cz,sz,0,0, -sz,cz,0,0, 0,0,1,0, 0,0,0,1};
    Matrix4 result = MultiplyMatrix(MultiplyMatrix(rz, rx), ry);
    for (size_t row = 0; row < 3; ++row) for (size_t col = 0; col < 4; ++col) result[row * 4 + col] *= object.scale[row];
    result[12] = object.position[0]; result[13] = object.position[1]; result[14] = object.position[2];
    return result;
}
}
bool OutsideFrustum(const Matrix4& wvp, const std::array<float, 3>& minimum, const std::array<float, 3>& maximum) {
    // Row vectors, D3D clip volume: -w <= x,y <= w and 0 <= z <= w.
    for (int plane = 0; plane < 6; ++plane) {
        const int axis = plane / 2;
        const float sign = plane % 2 ? -1.f : 1.f;
        const float w = plane == 4 ? 0.f : 1.f;
        float support = sign * wvp[12 + axis] + w * wvp[15];
        float magnitude = std::abs(support);
        for (int row = 0; row < 3; ++row) {
            const float coefficient = sign * wvp[4 * row + axis] + w * wvp[4 * row + 3];
            const float term = coefficient * (coefficient >= 0 ? maximum[row] : minimum[row]);
            support += term;
            magnitude += std::abs(term);
        }
        if (support < -1e-5f * (1 + magnitude)) return true;
    }
    return false;
}

Matrix4 IdentityMatrix() { return {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}; }
Matrix4 MultiplyMatrix(const Matrix4& left, const Matrix4& right) {
    Matrix4 result{};
    for (size_t row = 0; row < 4; ++row) for (size_t col = 0; col < 4; ++col) {
        float sum = 0;
        for (size_t k = 0; k < 4; ++k) sum += left[row * 4 + k] * right[k * 4 + col];
        result[row * 4 + col] = sum;
    }
    return result;
}
std::vector<std::vector<size_t>> BuildHierarchyLevels(const std::vector<RenderSnapshot>& snapshot) {
    ZoneScopedN("Render.Hierarchy");
    std::vector<std::vector<size_t>> children(snapshot.size()), levels;
    std::vector<size_t> roots;
    for (size_t i = 0; i < snapshot.size(); ++i) {
        const auto parent = snapshot[i].parent;
        if (parent < 0) roots.push_back(i);
        else {
            if (static_cast<size_t>(parent) >= snapshot.size() || static_cast<size_t>(parent) == i) throw std::runtime_error("Invalid hierarchy parent");
            children[static_cast<size_t>(parent)].push_back(i);
        }
    }
    size_t visited = 0;
    while (!roots.empty()) {
        visited += roots.size(); levels.push_back(std::move(roots)); roots.clear();
        for (size_t node : levels.back()) for (size_t child : children[node]) roots.push_back(child);
    }
    if (visited != snapshot.size()) throw std::runtime_error("Hierarchy contains a cycle");
    return levels;
}
RenderPreparationStats PrepareRenderObjects(const std::vector<RenderSnapshot>& snapshot, const Matrix4& viewProjection,
    std::vector<PreparedObject>& output, JobSystem* jobs, bool parallel, size_t grain) {
    ZoneScopedN("Render.PrepareObjects");
    const auto start = Clock::now();
    if (!grain) throw std::invalid_argument("Render grain must be positive");
    RenderPreparationStats stats;
    auto levels = BuildHierarchyLevels(snapshot);
    stats.hierarchyMs = Elapsed(start);
    const auto matricesStart = Clock::now();
    output.resize(snapshot.size());
    auto process = [&](const std::vector<size_t>& level, size_t first, size_t last) {
        ZoneScopedN("Render.PrepareRange");
        for (size_t n = first; n < last; ++n) {
            const size_t i = level[n]; const auto& object = snapshot[i];
            const auto local = LocalMatrix(object);
            // DirectX uses row vectors: the child's local transform precedes its parent.
            output[i].world = object.parent < 0 ? local : MultiplyMatrix(local, output[static_cast<size_t>(object.parent)].world);
            output[i].worldViewProjection = MultiplyMatrix(output[i].world, viewProjection);
            output[i].color = object.color;
        }
    };
    for (const auto& level : levels) {
        if (parallel && jobs && level.size() > grain) {
            JobGroup group;
            try { jobs->Dispatch(group, level.size(), grain, [&](size_t first, size_t last) { process(level, first, last); }); }
            catch (...) { jobs->Wait(group); throw; }
            jobs->Wait(group); // Publishes parent writes before processing the next depth.
        } else process(level, 0, level.size());
    }
    stats.matricesMs = Elapsed(matricesStart); stats.totalMs = Elapsed(start);
    return stats;
}
