#pragma once

#include "../Rendering/RenderAdapter.h"
#include "../States/StateManager.h"
#include "../ECS/World.h"
#include "Timer.h"
#include <Windows.h>
#include <memory>
#include <string>
#include "RuntimeOptions.h"
#include "../Jobs/JobSystem.h"
#include "../Resources/ResourceManager.h"
#include "../Profiling/Benchmark.h"

class Application {
public:
    explicit Application(RuntimeOptions options = {});
    ~Application();
    
    bool Initialize(HINSTANCE hInstance, int width = 800, int height = 600);
    void Run();
    void Shutdown();
    
    void ChangeState(const std::string& stateName);
    
    RenderAdapter* GetRenderer() const { return m_renderer.get(); }
    World* GetWorld() const { return m_world.get(); }
    JobSystem* GetJobs() const { return m_jobs.get(); }
    ResourceManager* GetResources() const { return m_resources.get(); }
    const RuntimeOptions& GetOptions() const { return m_options; }
    HWND GetWindowHandle() const { return m_hwnd; }
    
    bool IsRunning() const { return m_isRunning; }
    void Quit() { m_isRunning = false; }

private:
    bool CreateAppWindow(HINSTANCE hInstance, int width, int height);
    void ProcessMessages();
    void Update(float deltaTime);
    void Render();
    
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    
    HWND m_hwnd;
    int m_width;
    int m_height;
    bool m_isRunning;
    
    std::unique_ptr<RenderAdapter> m_renderer;
    std::unique_ptr<StateManager> m_stateManager;
    std::unique_ptr<World> m_world;
    Timer m_timer;
    RuntimeOptions m_options;
    std::unique_ptr<JobSystem> m_jobs;
    std::unique_ptr<ResourceManager> m_resources;
    std::unique_ptr<BenchmarkRecorder> m_benchmark;
    size_t m_frameNumber = 0;
};
