#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

class JobSystem;
class World;

class ScriptSystem {
public:
    using KeyQuery = std::function<bool(const std::string&)>;

    ScriptSystem(JobSystem& jobs, KeyQuery keyDown);
    ~ScriptSystem();

    void RequestReload();
    void PumpReload(World& world);
    bool IsReloading() const;
    bool Start(World& world);
    void Update(float deltaTime);
    void Stop();

    const std::filesystem::path& AssetRoot() const;
    const std::string& ReloadStatus() const;
    const std::string& GameStatus() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
