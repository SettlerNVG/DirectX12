#include "Application.h"
#include <stdexcept>
#include "../Rendering/D3D12Adapter.h"
#include "../States/EditorState.h"
#include "../Input/InputManager.h"
#include "../Utils/Logger.h"
#include "../Resources/ResourceCatalog.h"
#include "../Profiling/Profiler.h"
#include <chrono>
#include <filesystem>
#include <sstream>
#include <iostream>
#include <stdio.h>

Application::Application(RuntimeOptions options)
    : m_hwnd(nullptr)
    , m_width(800)
    , m_height(600)
    , m_isRunning(false), m_options(std::move(options)) {
}

Application::~Application() {
    try { Shutdown(); }
    catch (const std::exception& e) { LOG_ERROR(std::string("Application teardown: ") + e.what()); }
}

bool Application::Initialize(HINSTANCE hInstance, int width, int height) {
    NameProfileThread("Main");
    if (!m_options.projectRoot.empty()) std::filesystem::current_path(std::filesystem::u8path(m_options.projectRoot));
    if (!m_options.benchmarkOutput.empty()) Logger::GetInstance().EnableConsoleOutput(false);
    // Создаем консольное окно для логов
    AllocConsole();
    SetConsoleTitleW(L"Game Engine - Console Logs");
    
    LOG_INFO("=== Initializing AID5.1 WYSIWYG Editor ===");
    
    m_width = width;
    m_height = height;
    
    // Создание окна
    if (!CreateAppWindow(hInstance, width, height)) {
        LOG_ERROR("Failed to create application window");
        return false;
    }
    
    // Создание адаптера рендеринга
    m_renderer = std::make_unique<D3D12Adapter>();
    RECT client{};
    GetClientRect(m_hwnd, &client);
    m_width = client.right;
    m_height = client.bottom;
    if (!m_renderer->Initialize(m_hwnd, m_width, m_height)) {
        LOG_ERROR("Failed to initialize renderer");
        return false;
    }
    
    m_renderer->SetVSync(m_options.vsync);
    m_jobs = std::make_unique<JobSystem>(JobSystem::Config{m_options.workers, m_options.streamingWorkers});
    m_options.workers = m_jobs->GetStats().computeWorkers;
    auto* uploader = dynamic_cast<ResourceUploader*>(m_renderer.get());
    if (!uploader) throw std::runtime_error("Renderer does not support resource uploads");
    m_resources = std::make_unique<ResourceManager>(*m_jobs, *uploader);
    m_resources->SetSynchronous(m_options.baseline);
    m_benchmark = std::make_unique<BenchmarkRecorder>(m_options);

    // Создание ECS World - теперь управляется EditorState
    // m_world = std::make_unique<World>();
    // LOG_INFO("ECS World created");
    
    // Создание менеджера состояний
    m_stateManager = std::make_unique<StateManager>();
    
    // Создание и регистрация EditorState
    auto editorState = std::make_unique<EditorState>();
    if (!editorState->Initialize(m_hwnd, m_renderer.get(), m_jobs.get(), m_resources.get(), m_options)) {
        LOG_ERROR("Failed to initialize EditorState");
        return false;
    }
    
    m_stateManager->RegisterState("EditorState", std::move(editorState));
    
    // Установка начального состояния - редактор
    m_stateManager->ChangeState("EditorState");
    
    // Инициализация InputManager - теперь управляется EditorState
    // InputManager::GetInstance().Initialize(m_hwnd);
    // LOG_INFO("InputManager initialized");
    
    // Запуск таймера
    m_timer.Start();
    
    m_isRunning = true;
    
    LOG_INFO("=== AID5.1 WYSIWYG Editor Initialized Successfully ===");
    return true;
}

void Application::Run() {
    LOG_INFO("Starting main game loop");
    const auto loopStart = std::chrono::steady_clock::now();
    
    while (m_isRunning) {
        ZoneScopedN("Frame");
        const auto frameStart = std::chrono::steady_clock::now();
        ProcessMessages();
        if (!m_isRunning) break;
        if (IsIconic(m_hwnd)) {
            WaitMessage();
            m_timer.Tick();
            continue;
        }
        RECT client{};
        GetClientRect(m_hwnd, &client);
        if (client.right > 0 && client.bottom > 0 && (m_width != client.right || m_height != client.bottom)) {
            m_renderer->Resize(client.right, client.bottom);
            m_width = client.right;
            m_height = client.bottom;
        }
        
        m_timer.Tick();
        float deltaTime = m_timer.GetDeltaTime();
        
        const auto updateStart = std::chrono::steady_clock::now();
        Update(deltaTime);
        const auto renderStart = std::chrono::steady_clock::now();
        Render();
        const auto frameEnd = std::chrono::steady_clock::now();
        auto ms = [](auto first, auto last) { return std::chrono::duration<double, std::milli>(last - first).count(); };
        FrameSample sample;
        sample.frame = m_frameNumber++; sample.frameMs = ms(frameStart, frameEnd);
        sample.elapsedMs = ms(loopStart, frameStart);
        sample.updateMs = ms(updateStart, renderStart); sample.renderMs = ms(renderStart, frameEnd);
        if (auto* state = dynamic_cast<EditorState*>(m_stateManager->GetCurrentState())) {
            sample.prepareMs = state->GetPrepareMs(); sample.snapshotMs = state->GetSnapshotMs(); sample.submitMs = state->GetSubmitMs();
        }
        const auto resources = m_resources->GetStats(); const auto jobs = m_jobs->GetStats();
        sample.pumpMs = resources.pumpMs; sample.queuedJobs = jobs.queued; sample.activeJobs = jobs.active;
        sample.pendingResources = resources.queued + resources.loading + resources.cpuReady + resources.uploading;
        sample.readyResources = resources.ready; sample.failedResources = resources.failed;
        TracyPlot("Jobs.Queued", static_cast<int64_t>(jobs.queued)); TracyPlot("Jobs.Active", static_cast<int64_t>(jobs.active));
        if (m_benchmark->Record(sample)) Quit();
        if (m_options.quitFrame && m_frameNumber >= m_options.quitFrame) Quit();
        FrameMark;
        
        // Логирование FPS каждую секунду
        static float fpsLogTimer = 0.0f;
        fpsLogTimer += deltaTime;
        if (fpsLogTimer >= 1.0f && !m_benchmark->Enabled()) {
            std::ostringstream oss;
            oss << "FPS: " << m_timer.GetFPS() << " | DeltaTime: " << deltaTime * 1000.0f << "ms";
            LOG_DEBUG(oss.str());
            fpsLogTimer = 0.0f;
        }
    }
    
    LOG_INFO("Main game loop ended");
    m_benchmark->Write();
}

void Application::Shutdown() {
    if (!m_hwnd && !m_renderer && !m_jobs && !m_stateManager) return;
    std::exception_ptr gpuError;
    m_isRunning = false;
    LOG_INFO("Shutting down application");
    if (m_stateManager) if (auto* state = dynamic_cast<EditorState*>(m_stateManager->GetCurrentState())) state->CancelBackgroundWork();
    if (m_resources) m_resources->Shutdown();
    ResourceCatalog::GetInstance().Shutdown();
    if (m_jobs) m_jobs->Shutdown();
    if (m_renderer) {
        try { m_renderer->FlushGpu(); }
        catch (...) { gpuError = std::current_exception(); }
    }
    m_stateManager.reset();
    m_resources.reset();
    m_jobs.reset();
    
    if (m_world) {
        m_world->Clear();
        m_world.reset();
    }
    
    if (m_renderer) {
        m_renderer->Shutdown();
        m_renderer.reset();
    }
    
    if (m_hwnd) {
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    
    // Освобождаем консоль
    FreeConsole();
    if (gpuError) std::rethrow_exception(gpuError);
}

void Application::ChangeState(const std::string& stateName) {
    m_stateManager->ChangeState(stateName);
}

bool Application::CreateAppWindow(HINSTANCE hInstance, int width, int height) {
    WNDCLASSEX wc = {};
    wc.cbSize = sizeof(WNDCLASSEX);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"GameEngineWindowClass";
    
    if (!RegisterClassEx(&wc)) {
        LOG_ERROR("Failed to register window class");
        return false;
    }
    
    RECT windowRect = { 0, 0, width, height };
    AdjustWindowRect(&windowRect, WS_OVERLAPPEDWINDOW, FALSE);
    
    m_hwnd = CreateWindowEx(
        0,
        L"GameEngineWindowClass",
        L"AID Studio",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        windowRect.right - windowRect.left,
        windowRect.bottom - windowRect.top,
        nullptr,
        nullptr,
        hInstance,
        this
    );
    
    if (!m_hwnd) {
        LOG_ERROR("Failed to create window");
        return false;
    }
    
    ShowWindow(m_hwnd, SW_SHOW);
    UpdateWindow(m_hwnd);
    
    LOG_INFO("Application window created successfully");
    return true;
}

void Application::ProcessMessages() {
    MSG msg = {};
    while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            m_isRunning = false;
        }
        
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
}

void Application::Update(float deltaTime) {
    // InputManager теперь управляется EditorState
    // InputManager::GetInstance().Update();
    
    m_stateManager->Update(deltaTime);
}

void Application::Render() {
    m_renderer->BeginFrame();
    
    // ECS системы теперь управляются EditorState
    // m_world->UpdateSystems(m_timer.GetDeltaTime());
    
    m_stateManager->Render();
    
    m_renderer->EndFrame();
}

LRESULT CALLBACK Application::WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    Application* app = nullptr;
    
    if (msg == WM_CREATE) {
        CREATESTRUCT* pCreate = reinterpret_cast<CREATESTRUCT*>(lParam);
        app = reinterpret_cast<Application*>(pCreate->lpCreateParams);
        SetWindowLongPtr(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    } else {
        app = reinterpret_cast<Application*>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
    }
    
    // Передаем сообщение в EditorState для обработки ImGui
    if (app && app->m_stateManager) {
        auto currentState = app->m_stateManager->GetCurrentState();
        if (currentState && currentState->GetName() == "EditorState") {
            EditorState* editorState = static_cast<EditorState*>(currentState);
            if (editorState->HandleWindowMessage(hwnd, msg, wParam, lParam)) {
                return true; // ImGui обработал сообщение
            }
        }
    }
    
    switch (msg) {
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    
    return DefWindowProc(hwnd, msg, wParam, lParam);
}
