#include "Core/Application.h"
#include "Rendering/D3D12Adapter.h"
#include "Utils/Logger.h"
#include <Windows.h>
#include <shellapi.h>
#include <algorithm>
#include <vector>
#include <stdexcept>

void RunAudioTest();

int WINAPI WinMain(
    _In_ HINSTANCE hInstance,
    _In_opt_ HINSTANCE hPrevInstance,
    _In_ LPSTR lpCmdLine,
    _In_ int nShowCmd)
{
    AllocConsole();
    FILE* consoleFile = nullptr;
    freopen_s(&consoleFile, "CONOUT$", "w", stdout);
    freopen_s(&consoleFile, "CONOUT$", "w", stderr);
    int exitCode = 0;
    bool automated = false;
    try {
        int count = 0;
        LPWSTR* wideArgs = CommandLineToArgvW(GetCommandLineW(), &count);
        if (!wideArgs) throw std::runtime_error("Cannot read command line");
        std::vector<std::string> args;
        try {
            for (int i = 1; i < count; ++i) {
                const int size = WideCharToMultiByte(CP_UTF8, 0, wideArgs[i], -1, nullptr, 0, nullptr, nullptr);
                if (size <= 0) throw std::runtime_error("Cannot convert command line to UTF-8");
                std::string text(static_cast<size_t>(size), '\0');
                WideCharToMultiByte(CP_UTF8, 0, wideArgs[i], -1, text.data(), size, nullptr, nullptr);
                text.pop_back(); args.push_back(std::move(text));
            }
        } catch (...) { LocalFree(wideArgs); throw; }
        LocalFree(wideArgs);
        automated = std::find(args.begin(), args.end(), "--benchmark-output") != args.end()
            || std::find(args.begin(), args.end(), "--quit-frame") != args.end();
        if (args.size() == 1 && args.front() == "--audio-test") {
            automated = true;
            RunAudioTest();
            LOG_INFO("Audio test passed");
        } else if (args.size() == 1 && args.front() == "--render-test") {
            automated = true;
            D3D12Adapter::RunRenderTest();
            LOG_INFO("Offscreen render test passed");
        } else {
            Application app(RuntimeOptions::Parse(args));
            if (!app.Initialize(hInstance, 1600, 900)) throw std::runtime_error("Failed to initialize application; see engine.log");
            app.Run();
            app.Shutdown();
        }
    } catch (const std::exception& e) {
        LOG_ERROR(e.what());
        if (!automated) MessageBoxA(nullptr, e.what(), "AID5.1 error", MB_OK | MB_ICONERROR);
        exitCode = 1;
    }
    if (consoleFile) fclose(consoleFile);
    FreeConsole();
    return exitCode;
}
