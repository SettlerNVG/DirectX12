#pragma once
#include "../Core/RuntimeOptions.h"
#include <vector>

struct FrameSample {
    size_t frame = 0;
    double frameMs = 0, updateMs = 0, renderMs = 0, prepareMs = 0, snapshotMs = 0, submitMs = 0, pumpMs = 0;
    double elapsedMs = 0;
    size_t queuedJobs = 0, activeJobs = 0, pendingResources = 0, readyResources = 0, failedResources = 0;
};
class BenchmarkRecorder {
public:
    explicit BenchmarkRecorder(const RuntimeOptions& options) : m_options(options) { if (Enabled()) m_samples.reserve(options.measureFrames); }
    bool Enabled() const { return !m_options.benchmarkOutput.empty(); }
    bool Record(const FrameSample& sample);
    void Write() const;
private:
    RuntimeOptions m_options;
    std::vector<FrameSample> m_samples;
};
