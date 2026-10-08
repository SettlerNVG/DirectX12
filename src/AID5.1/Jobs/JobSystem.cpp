#include "JobSystem.h"
#include "../Profiling/Profiler.h"
#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <string>

JobSystem::JobSystem() : JobSystem(Config{}) {}

JobSystem::JobSystem(Config config) {
    const size_t hardware = (std::max)(1u, std::thread::hardware_concurrency());
    config.streamingWorkers = (std::max)(size_t{1}, config.streamingWorkers);
    if (!config.computeWorkers) {
        config.computeWorkers = hardware > config.streamingWorkers + 1
            ? hardware - config.streamingWorkers - 1 : 1;
    }
    try {
        for (size_t i = 0; i < config.computeWorkers; ++i) {
            m_compute.workers.emplace_back([this, i] {
                const std::string name = "Job.Compute." + std::to_string(i);
                Worker(m_compute, name.c_str());
            });
        }
        for (size_t i = 0; i < config.streamingWorkers; ++i) {
            m_streaming.workers.emplace_back([this, i] {
                const std::string name = "Job.Streaming." + std::to_string(i);
                Worker(m_streaming, name.c_str());
            });
        }
    } catch (...) { Shutdown(); throw; }
}

JobSystem::~JobSystem() { Shutdown(); }
JobSystem::Lane& JobSystem::SelectLane(JobLane lane) {
    return lane == JobLane::Compute ? m_compute : m_streaming;
}

bool JobSystem::Submit(JobGroup& group, std::function<void()> task, JobLane laneId, JobPriority priority) {
    ZoneScopedN("Job.Submit");
    if (!task) throw std::invalid_argument("Empty job");
    auto& lane = SelectLane(laneId);
    {
        std::lock_guard<std::mutex> lock(lane.mutex);
        if (lane.stopping) return false;
        // Enqueue first: a failed allocation must not leave an unfinished counter.
        lane.queues[static_cast<size_t>(priority)].push_back({std::move(task), group.m_state});
        group.m_state->remaining.fetch_add(1, std::memory_order_relaxed);
        m_queued.fetch_add(1, std::memory_order_relaxed);
    }
    lane.available.notify_one();
    return true;
}

void JobSystem::Dispatch(JobGroup& group, size_t count, size_t grain,
                         const std::function<void(size_t, size_t)>& range, JobPriority priority) {
    ZoneScopedN("Job.Dispatch");
    if (!grain || !range) throw std::invalid_argument("Invalid dispatch");
    for (size_t first = 0; first < count;) {
        const size_t last = first + (std::min)(grain, count - first);
        if (!Submit(group, [range, first, last] { range(first, last); }, JobLane::Compute, priority)) {
            throw std::runtime_error("Job system has stopped");
        }
        first = last;
    }
}

bool JobSystem::PopLocked(Lane& lane, Job& job) {
    // Weighted round-robin (8 high, 4 normal, 1 low) avoids starvation.
    const size_t ticket = lane.ticket++ % 13;
    size_t index = ticket < 8 ? 0 : (ticket < 12 ? 1 : 2);
    if (lane.queues[index].empty()) {
        index = 3;
        for (size_t i = 0; i < 3; ++i) if (!lane.queues[i].empty()) { index = i; break; }
    }
    if (index == 3) return false;
    job = std::move(lane.queues[index].front());
    lane.queues[index].pop_front();
    m_queued.fetch_sub(1, std::memory_order_relaxed);
    return true;
}

void JobSystem::Finish(const std::shared_ptr<JobGroup::State>& group, std::exception_ptr error) {
    // Completion and predicate use the same mutex: notifications cannot be lost.
    std::lock_guard<std::mutex> lock(group->mutex);
    if (error && !group->error) group->error = error;
    if (group->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) group->completed.notify_all();
}

void JobSystem::Execute(Job job) {
    ZoneScopedN("Job.Execute");
    m_active.fetch_add(1, std::memory_order_relaxed);
    std::exception_ptr error;
    try { job.task(); } catch (...) { error = std::current_exception(); }
    m_active.fetch_sub(1, std::memory_order_relaxed);
    m_completed.fetch_add(1, std::memory_order_relaxed);
    Finish(job.group, error);
}

void JobSystem::Worker(Lane& lane, const char* name) {
    NameProfileThread(name);
    for (;;) {
        Job job;
        {
            ZoneScopedN("Job.WorkerWait");
            std::unique_lock<std::mutex> lock(lane.mutex);
            lane.available.wait(lock, [&] {
                return lane.stopping || !lane.queues[0].empty() || !lane.queues[1].empty() || !lane.queues[2].empty();
            });
            if (!PopLocked(lane, job)) { if (lane.stopping) return; else continue; }
        }
        Execute(std::move(job));
    }
}

bool JobSystem::HelpCompute() {
    Job job;
    {
        std::lock_guard<std::mutex> lock(m_compute.mutex);
        if (!PopLocked(m_compute, job)) return false;
    }
    Execute(std::move(job));
    return true;
}

void JobSystem::Wait(const JobGroup& group) {
    ZoneScopedN("Job.Wait");
    while (!group.IsComplete()) {
        if (HelpCompute()) continue;
        std::unique_lock<std::mutex> lock(group.m_state->mutex);
        group.m_state->completed.wait_for(lock, std::chrono::milliseconds(1), [&] { return group.IsComplete(); });
    }
    std::lock_guard<std::mutex> lock(group.m_state->mutex);
    if (group.m_state->error) std::rethrow_exception(group.m_state->error);
}

void JobSystem::Shutdown() {
    ZoneScopedN("Job.Shutdown");
    std::lock_guard<std::mutex> shutdownLock(m_shutdownMutex);
    for (Lane* lane : {&m_compute, &m_streaming}) {
        {
            std::lock_guard<std::mutex> lock(lane->mutex);
            lane->stopping = true;
            for (auto& queue : lane->queues) {
                for (auto& job : queue) {
                    Finish(job.group, std::make_exception_ptr(std::runtime_error("Queued job cancelled at shutdown")));
                    m_queued.fetch_sub(1, std::memory_order_relaxed);
                }
                queue.clear();
            }
        }
        lane->available.notify_all();
    }
    for (Lane* lane : {&m_compute, &m_streaming}) {
        for (auto& worker : lane->workers) if (worker.joinable()) worker.join();
        lane->workers.clear();
    }
}

JobSystemStats JobSystem::GetStats() const {
    return {m_queued.load(), m_active.load(), m_completed.load(), m_compute.workers.size(), m_streaming.workers.size()};
}
