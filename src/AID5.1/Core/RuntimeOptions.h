#pragma once
#include <cstddef>
#include <string>
#include <vector>

struct RuntimeOptions {
    bool baseline = false, serialRenderPreparation = false, vsync = true;
    bool materialBenchmark = false;
    size_t workers = 0, streamingWorkers = 2, entities = 0;
    size_t warmupFrames = 300, measureFrames = 1800, loadFrame = 420, quitFrame = 0;
    std::string benchmarkOutput, projectRoot;
    static RuntimeOptions Parse(const std::vector<std::string>& args);
};
