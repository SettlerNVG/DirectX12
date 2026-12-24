#include "JobSystem.h"
#include "../Profiling/Profiler.h"
#include <algorithm>
#include <chrono>
#include <new>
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
        m_compute.workerCount.store(m_compute.workers.size(), std::memory_order_relaxed);
        m_streaming.workerCount.store(m_streaming.workers.size(), std::memory_order_relaxed);
    } catch (...) { Shutdown(); throw; }
}

JobSystem::~JobSystem() { Shutdown(); }
JobSystem::Lane& JobSystem::SelectLane(JobLane lane) {
    return lane == JobLane::Compute ? m_compute : m_streaming;
}

bool JobSystem::Lane::BeginSubmit() {
    size_t state = submissions.load(std::memory_order_relaxed);
    do {
        if (state & Closed) return false;
    } while (!submissions.compare_exchange_weak(state, state + 1, std::memory_order_relaxed));
    return true;
}

void JobSystem::Lane::EndSubmit() {
    if (submissions.fetch_sub(1, std::memory_order_acq_rel) == (Closed | 1)) {
        submissionsDrained.signal();
    }
}

void JobSystem::Lane::CloseSubmissions() {
    const size_t previous = submissions.fetch_or(Closed, std::memory_order_acq_rel);
    if (previous != 0) submissionsDrained.wait();
}

bool JobSystem::Lane::IsStopping() const {
    return (submissions.load(std::memory_order_acquire) & Closed) != 0;
}

bool JobSystem::Submit(JobGroup& group, std::function<void()> task, JobLane laneId, JobPriority priority) {
    ZoneScopedN("Job.Submit");
    if (!task) throw std::invalid_argument("Empty job");
    auto& lane = SelectLane(laneId);
    if (!lane.BeginSubmit()) return false;
    struct Submission {
        Lane& lane;
        ~Submission() { lane.EndSubmit(); }
    } submission{lane};

    auto& queue = lane.queues.at(static_cast<size_t>(priority));
    const auto state = group.m_state;
    // A worker holding another permit can already pick up the newly published job.
    state->remaining.fetch_add(1, std::memory_order_relaxed);
    m_queued.fetch_add(1, std::memory_order_relaxed);
    try {
        if (!queue.enqueue(Job{std::move(task), state})) throw std::bad_alloc{};
    } catch (...) {
        m_queued.fetch_sub(1, std::memory_order_relaxed);
        Finish(state);
        throw;
    }
    lane.available.signal();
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

bool JobSystem::TakeAvailableJob(Lane& lane, Job& job) {
    // Weighted round-robin (8 high, 4 normal, 1 low) avoids starvation.
    constexpr size_t order[3][3] = {{0, 1, 2}, {1, 0, 2}, {2, 0, 1}};
    const size_t ticket = lane.ticket.fetch_add(1, std::memory_order_relaxed) % 13;
    const size_t preferred = ticket < 8 ? 0 : (ticket < 12 ? 1 : 2);
    while (!lane.IsStopping()) {
        for (size_t index : order[preferred]) {
            if (lane.queues[index].try_dequeue(job)) {
                m_queued.fetch_sub(1, std::memory_order_relaxed);
                return true;
            }
        }
        // The acquired permit accounts for a job, but a scan across priorities can race other consumers.
        std::this_thread::yield();
    }
    return false;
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
            lane.available.wait();
        }
        if (!TakeAvailableJob(lane, job)) return;
        Execute(std::move(job));
    }
}

bool JobSystem::HelpCompute() {
    Job job;
    if (!m_compute.available.tryWait() || !TakeAvailableJob(m_compute, job)) return false;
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
    if (m_compute.IsStopping()) return;

    for (Lane* lane : {&m_compute, &m_streaming}) {
        lane->CloseSubmissions();
        if (!lane->workers.empty()) lane->available.signal(lane->workers.size());
    }
    const auto cancelled = std::make_exception_ptr(std::runtime_error("Queued job cancelled at shutdown"));
    // Complete cancelled groups before joining workers that may be waiting for them.
    for (Lane* lane : {&m_compute, &m_streaming}) {
        for (auto& queue : lane->queues) {
            Job job;
            while (queue.try_dequeue(job)) {
                m_queued.fetch_sub(1, std::memory_order_relaxed);
                Finish(job.group, cancelled);
            }
        }
    }
    for (Lane* lane : {&m_compute, &m_streaming}) {
        for (auto& worker : lane->workers) if (worker.joinable()) worker.join();
        lane->workers.clear();
        lane->workerCount.store(0, std::memory_order_relaxed);
    }
}

JobSystemStats JobSystem::GetStats() const {
    return {m_queued.load(), m_active.load(), m_completed.load(),
        m_compute.workerCount.load(), m_streaming.workerCount.load()};
}
