#include "Benchmark.h"
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <stdexcept>

bool BenchmarkRecorder::Record(const FrameSample& sample) {
    if (!Enabled() || sample.frame < m_options.warmupFrames || m_samples.size() >= m_options.measureFrames) return false;
    m_samples.push_back(sample); return m_samples.size() == m_options.measureFrames;
}
void BenchmarkRecorder::Write() const {
    if (!Enabled()) return;
    const auto path = std::filesystem::u8path(m_options.benchmarkOutput);
    if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path());
    std::ofstream file(path);
    if (!file) throw std::runtime_error("Cannot write benchmark CSV");
    file << "mode,frame,frame_ms,update_ms,render_ms,render_prepare_ms,snapshot_ms,render_submit_ms,resource_pump_ms,queued_jobs,active_jobs,pending_resources,ready_resources,failed_resources,entities,compute_workers,stream_workers,warmup_frames,load_frame,vsync,elapsed_ms\n";
    file << std::fixed << std::setprecision(6);
    const char* mode = m_options.materialBenchmark ? "materials" : m_options.baseline ? "baseline" : m_options.serialRenderPreparation ? "streaming-only" : "jobs";
    for (const auto& sample : m_samples) {
        file << mode << ',' << sample.frame << ',' << sample.frameMs << ',' << sample.updateMs << ',' << sample.renderMs
             << ',' << sample.prepareMs << ',' << sample.snapshotMs << ',' << sample.submitMs << ',' << sample.pumpMs << ',' << sample.queuedJobs << ',' << sample.activeJobs
             << ',' << sample.pendingResources << ',' << sample.readyResources << ',' << sample.failedResources << ',' << m_options.entities << ',' << m_options.workers
             << ',' << m_options.streamingWorkers << ',' << m_options.warmupFrames << ',' << m_options.loadFrame << ',' << (m_options.vsync ? 1 : 0)
             << ',' << sample.elapsedMs << '\n';
    }
    file.flush(); if (!file) throw std::runtime_error("Writing benchmark CSV failed");
}
