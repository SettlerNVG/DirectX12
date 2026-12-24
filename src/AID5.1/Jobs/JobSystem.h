#pragma once

#include "../ThirdParty/concurrentqueue/concurrentqueue.h"
#include "../ThirdParty/concurrentqueue/lightweightsemaphore.h"
#include <array>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

enum class JobLane { Compute, Streaming };
enum class JobPriority { High, Normal, Low };

class JobGroup {
public:
    bool IsComplete() const { return m_state->remaining.load(std::memory_order_acquire) == 0; }
private:
    struct State {
        std::atomic<size_t> remaining{0};
        std::mutex mutex;
        std::condition_variable completed;
        std::exception_ptr error;
    };
    std::shared_ptr<State> m_state = std::make_shared<State>();
    friend class JobSystem;
};

struct JobSystemStats {
    size_t queued = 0;
    size_t active = 0;
    size_t completed = 0;
    size_t computeWorkers = 0;
    size_t streamingWorkers = 0;
};

// Application owns this subsystem. Every engine background task enters here.
// Streaming workers never depend on the frame pump; compute waits help execute work.
class JobSystem {
public:
    struct Config { size_t computeWorkers = 0; size_t streamingWorkers = 2; };
    JobSystem();
    explicit JobSystem(Config config);
    ~JobSystem();
    JobSystem(const JobSystem&) = delete;
    JobSystem& operator=(const JobSystem&) = delete;

    bool Submit(JobGroup& group, std::function<void()> task,
                JobLane lane = JobLane::Compute, JobPriority priority = JobPriority::Normal);
    void Dispatch(JobGroup& group, size_t count, size_t grain,
                  const std::function<void(size_t, size_t)>& range,
                  JobPriority priority = JobPriority::High);
    void Wait(const JobGroup& group);
    // Rejects submissions, cancels queued jobs, finishes running jobs, joins all workers.
    void Shutdown();
    JobSystemStats GetStats() const;

private:
    struct Job { std::function<void()> task; std::shared_ptr<JobGroup::State> group; };
    struct Lane {
        std::array<moodycamel::ConcurrentQueue<Job>, 3> queues;
        moodycamel::LightweightSemaphore available;
        std::vector<std::thread> workers;
        std::atomic<size_t> workerCount{0}, ticket{0};

        bool BeginSubmit();
        void EndSubmit();
        void CloseSubmissions();
        bool IsStopping() const;

    private:
        // The high bit closes admission. The low bits count publishers still inside Submit.
        static constexpr size_t Closed = size_t{1} << (std::numeric_limits<size_t>::digits - 1);
        std::atomic<size_t> submissions{0};
        moodycamel::LightweightSemaphore submissionsDrained;
    };
    Lane m_compute, m_streaming;
    std::atomic<size_t> m_queued{0}, m_active{0}, m_completed{0};
    std::mutex m_shutdownMutex;
    Lane& SelectLane(JobLane lane);
    bool TakeAvailableJob(Lane& lane, Job& job);
    bool HelpCompute();
    void Worker(Lane& lane, const char* name);
    void Execute(Job job);
    static void Finish(const std::shared_ptr<JobGroup::State>& group, std::exception_ptr error = {});
};
