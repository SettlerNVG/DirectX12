#include "ScriptSystem.h"
#include <pybind11/embed.h>
#include <pybind11/stl.h>

#include "../Jobs/JobSystem.h"
#include "../Profiling/Profiler.h"
#include "../Resources/CreateSceneEntity.h"
#include "../Utils/Logger.h"
#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;
namespace py = pybind11;

namespace {
struct Content {
    struct Source { std::string path, text; };
    std::map<std::string, Source> scripts;
    std::map<std::string, SceneEntityData> prefabs;
};

struct ScriptContext {
    World* world = nullptr;
    std::shared_ptr<const Content> content;
    ScriptSystem::KeyQuery keyQuery;
    std::unordered_set<Entity> spawned;
    std::string status;

    bool KeyDown(const std::string& key) const { return world && keyQuery(key); }
    bool Alive(Entity entity) const { return world && world->IsEntityValid(entity); }

    std::optional<Entity> Find(const std::string& tag) const {
        if (world) for (Entity entity : world->GetAllEntities()) {
            const auto* name = world->GetComponent<Tag>(entity);
            if (name && name->name == tag) return entity;
        }
        return std::nullopt;
    }

    std::optional<std::array<float, 3>> Position(Entity entity) const {
        const auto* transform = world ? world->GetComponent<Transform>(entity) : nullptr;
        if (!transform) return std::nullopt;
        const auto& p = transform->position;
        return std::array<float, 3>{p.x, p.y, p.z};
    }

    bool SetPosition(Entity entity, const std::array<float, 3>& p) {
        if (!std::all_of(p.begin(), p.end(), [](float n) { return std::isfinite(n); })) {
            throw std::invalid_argument("Position must be finite");
        }
        auto* transform = world ? world->GetComponent<Transform>(entity) : nullptr;
        if (!transform) return false;
        transform->position = DirectX::XMFLOAT3(p.data());
        return true;
    }

    bool SetColor(Entity entity, const std::array<float, 4>& color) {
        if (!std::all_of(color.begin(), color.end(), [](float n) { return n >= 0.0f && n <= 1.0f; })) {
            throw std::invalid_argument("Color channels must be between 0 and 1");
        }
        auto* mesh = world ? world->GetComponent<MeshRenderer>(entity) : nullptr;
        if (!mesh) return false;
        mesh->color = DirectX::XMFLOAT4(color.data());
        return true;
    }

    std::optional<Entity> Near(Entity center, const std::string& tag, double radius) const {
        if (!std::isfinite(radius) || radius < 0.0) throw std::invalid_argument("Radius must be finite and nonnegative");
        const auto origin = Position(center);
        if (!origin) return std::nullopt;
        for (Entity entity : world->GetAllEntities()) {
            const auto* name = world->GetComponent<Tag>(entity);
            if (entity == center || !name || name->name != tag) continue;
            const auto p = Position(entity);
            if (!p) continue;
            const double x = double((*p)[0]) - (*origin)[0];
            const double y = double((*p)[1]) - (*origin)[1];
            const double z = double((*p)[2]) - (*origin)[2];
            if (x*x + y*y + z*z <= radius*radius) return entity;
        }
        return std::nullopt;
    }

    std::optional<Entity> Spawn(const std::string& prefab, const std::array<float, 3>& position) {
        if (!world) return std::nullopt;
        auto found = content->prefabs.find(prefab);
        if (found == content->prefabs.end()) throw std::invalid_argument("Unknown prefab: " + prefab);
        if (!std::all_of(position.begin(), position.end(), [](float n) { return std::isfinite(n); })) {
            throw std::invalid_argument("Position must be finite");
        }
        auto definition = found->second;
        definition.transform->position = position;
        const Entity entity = CreateSceneEntity(*world, definition);
        try { spawned.insert(entity); }
        catch (...) { world->DestroyEntity(entity); throw; }
        return entity;
    }

    bool Destroy(Entity entity) {
        if (!world || !spawned.erase(entity) || !Alive(entity)) return false;
        world->DestroyEntity(entity);
        return true;
    }
};

struct Behavior {
    Behavior(std::shared_ptr<ScriptContext> engine, Entity entity, py::dict fields)
        : engine(std::move(engine)), entity(entity), fields(std::move(fields)) {}
    virtual ~Behavior() = default;
    virtual void OnStart() {}
    virtual void OnUpdate(float) {}

    std::shared_ptr<ScriptContext> engine;
    Entity entity;
    py::dict fields;
};

struct PythonBehavior : Behavior {
    using Behavior::Behavior;
    void OnStart() override { PYBIND11_OVERRIDE_NAME(void, Behavior, "on_start", OnStart); }
    void OnUpdate(float dt) override { PYBIND11_OVERRIDE_NAME(void, Behavior, "on_update", OnUpdate, dt); }
};

PYBIND11_EMBEDDED_MODULE(aid_engine, module) {
    py::class_<ScriptContext, std::shared_ptr<ScriptContext>>(module, "Engine")
        .def("key_down", &ScriptContext::KeyDown)
        .def("find", &ScriptContext::Find)
        .def("alive", &ScriptContext::Alive)
        .def("position", &ScriptContext::Position)
        .def("set_position", &ScriptContext::SetPosition)
        .def("set_color", &ScriptContext::SetColor)
        .def("near", &ScriptContext::Near)
        .def("spawn", &ScriptContext::Spawn)
        .def("destroy", &ScriptContext::Destroy)
        .def("set_status", [](ScriptContext& engine, const std::string& text) {
            if (engine.world) engine.status = text;
        });
    py::class_<Behavior, PythonBehavior>(module, "Behavior")
        .def(py::init<std::shared_ptr<ScriptContext>, Entity, py::dict>())
        .def_readonly("engine", &Behavior::engine)
        .def_readonly("entity", &Behavior::entity)
        .def_readonly("fields", &Behavior::fields)
        .def("on_start", &Behavior::OnStart)
        .def("on_update", &Behavior::OnUpdate);
}

fs::path ExecutablePath() {
    std::wstring name(32768, L'\0');
    const auto size = GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
    if (!size || size >= name.size()) throw std::runtime_error("Cannot locate executable");
    name.resize(size);
    return name;
}

fs::path LocateAssets(const fs::path& executable) {
    for (auto dir = fs::current_path(); ; dir = dir.parent_path()) {
        for (const auto& candidate : {dir / "src/AID5.1/ScriptAssets", dir / "ScriptAssets"}) {
            if (fs::is_directory(candidate / "scripts")) return candidate;
        }
        if (dir == dir.parent_path()) break;
    }
    return executable.parent_path() / "ScriptAssets";
}

std::string PythonError(const py::error_already_set& error, const std::string& fallback) {
    std::string path = fallback;
    int line = 1;
    const auto value = error.value();
    const auto filename = py::getattr(value, "filename", py::none());
    const auto lineno = py::getattr(value, "lineno", py::none());
    if (py::isinstance<py::str>(filename)) path = filename.cast<std::string>();
    if (py::isinstance<py::int_>(lineno)) line = lineno.cast<int>();
    for (py::object trace = error.trace(); trace && !trace.is_none();) {
        path = trace.attr("tb_frame").attr("f_code").attr("co_filename").cast<std::string>();
        line = trace.attr("tb_lineno").cast<int>();
        py::object next = trace.attr("tb_next");
        trace = std::move(next);
    }
    return path + ":" + std::to_string(line) + ": " + error.what();
}

py::object Compile(const Content::Source& source) {
    try {
        return py::module_::import("builtins").attr("compile")(py::bytes(source.text), source.path, "exec", 0, true);
    } catch (const py::error_already_set& error) {
        throw std::runtime_error(PythonError(error, source.path));
    }
}

std::shared_ptr<const Content> ReadContent(const fs::path& root) {
    ZoneScopedN("Script.ReadAndValidate");
    auto content = std::make_shared<Content>();
    for (const auto& item : fs::directory_iterator(root / "scripts")) {
        if (!item.is_regular_file() || item.path().extension() != ".py") continue;
        const std::string path = fs::absolute(item.path()).u8string();
        std::ifstream file(item.path(), std::ios::binary | std::ios::ate);
        const auto size = file.tellg();
        if (size <= 0 || size > 1024 * 1024) throw std::runtime_error(path + ":1: expected 1 byte to 1 MiB of Python source");
        Content::Source source{path, std::string(static_cast<size_t>(size), '\0')};
        file.seekg(0);
        if (!file.read(source.text.data(), static_cast<std::streamsize>(size))) throw std::runtime_error(path + ":1: could not read source");
        content->scripts.emplace(item.path().filename().u8string(), std::move(source));
    }
    if (content->scripts.empty()) throw std::runtime_error((root / "scripts").u8string() + ":1: no Python scripts");
    for (const auto& item : fs::directory_iterator(root / "prefabs")) {
        if (!item.is_regular_file() || item.path().extension() != ".json") continue;
        const auto path = item.path().u8string();
        auto document = LoadSceneDocument(path);
        if (document.entities.size() != 1 || !document.entities.front().transform || document.entities.front().parent) {
            throw std::runtime_error(path + ":1: a prefab requires exactly one root entity with a transform");
        }
        content->prefabs.emplace(item.path().stem().u8string(), std::move(document.entities.front()));
    }
    py::gil_scoped_acquire gil;
    for (const auto& [name, source] : content->scripts) Compile(source);
    return content;
}

using Scripts = std::map<std::string, py::dict>;
Scripts ExecuteModules(const Content& content) {
    Scripts scripts;
    const auto exec = py::module_::import("builtins").attr("exec");
    for (const auto& [name, source] : content.scripts) {
        // shortcut: each file has its own globals; register real modules when local script imports are needed.
        py::dict scope;
        scope["__name__"] = "aid_gameplay";
        scope["__file__"] = source.path;
        try { exec(Compile(source), scope); }
        catch (const py::error_already_set& error) { throw std::runtime_error(PythonError(error, source.path)); }
        scripts.emplace(name, std::move(scope));
    }
    return scripts;
}

py::object BehaviorClass(const Scripts& scripts, const ScriptBehavior& component) {
    const auto script = scripts.find(component.file);
    if (script == scripts.end()) throw std::runtime_error(component.file + ":1: script not found");
    const auto name = py::str(component.className);
    if (script->second.contains(name)) {
        py::object type = script->second[name];
        if (py::isinstance<py::type>(type) && py::module_::import("builtins").attr("issubclass")(type, py::type::of<Behavior>()).cast<bool>()) {
            return type;
        }
    }
    throw std::runtime_error(component.file + ":1: " + component.className + " must extend aid_engine.Behavior");
}

struct ReloadResult {
    std::shared_ptr<const Content> content;
    std::string error;
};

struct PlaySession {
    std::shared_ptr<ScriptContext> context;
    std::unique_ptr<World> editScene;
    Scripts scripts;
    std::unordered_map<Entity, py::object> instances;
};
}

struct ScriptSystem::Impl {
    Impl(JobSystem& jobs, KeyQuery keyDown) : jobs(jobs), keyDown(std::move(keyDown)) {
        const auto executable = ExecutablePath();
        root = LocateAssets(executable);
        if (!fs::is_regular_file(executable.parent_path() / "python311.zip")) {
            throw std::runtime_error("Missing packaged python311.zip next to AID5.1.exe");
        }
        PyConfig config;
        PyConfig_InitIsolatedConfig(&config);
        config.install_signal_handlers = 0;
        config.write_bytecode = 0;
        const auto path = executable.wstring();
        if (const auto status = PyConfig_SetString(&config, &config.program_name, path.c_str()); PyStatus_Exception(status)) {
            const std::string error = status.err_msg ? status.err_msg : "Could not configure Python";
            PyConfig_Clear(&config);
            throw std::runtime_error(error);
        }
        interpreter = std::make_unique<py::scoped_interpreter>(&config, 0, nullptr, false);
        idleGil = std::make_unique<py::gil_scoped_release>();
    }

    JobSystem& jobs;
    KeyQuery keyDown;
    fs::path root;
    std::unique_ptr<py::scoped_interpreter> interpreter;
    std::unique_ptr<py::gil_scoped_release> idleGil;
    JobGroup reload;
    std::shared_ptr<ReloadResult> result;
    std::shared_ptr<const Content> content;
    std::unique_ptr<PlaySession> play;
    std::string status, empty;
};

ScriptSystem::ScriptSystem(JobSystem& jobs, KeyQuery keyDown) : m_impl(std::make_unique<Impl>(jobs, std::move(keyDown))) {
    RequestReload();
}

ScriptSystem::~ScriptSystem() {
    Stop();
    try { m_impl->jobs.Wait(m_impl->reload); }
    catch (...) {} // Shutdown may already have cancelled a queued reload.
}

const fs::path& ScriptSystem::AssetRoot() const { return m_impl->root; }
const std::string& ScriptSystem::ReloadStatus() const { return m_impl->status; }
const std::string& ScriptSystem::GameStatus() const { return m_impl->play ? m_impl->play->context->status : m_impl->empty; }
bool ScriptSystem::IsReloading() const { return bool(m_impl->result); }

void ScriptSystem::RequestReload() {
    if (m_impl->play || IsReloading()) return;
    m_impl->reload = JobGroup{};
    const auto result = std::make_shared<ReloadResult>();
    if (!m_impl->jobs.Submit(m_impl->reload, [result, root = m_impl->root] {
        try { result->content = ReadContent(root); }
        catch (const std::exception& error) { result->error = error.what(); }
    }, JobLane::Streaming, JobPriority::High)) return;
    m_impl->result = result;
    m_impl->status = "Reading and validating scripts...";
}

void ScriptSystem::PumpReload(World& world) {
    if (m_impl->play || !m_impl->result || !m_impl->reload.IsComplete()) return;
    const auto result = std::move(m_impl->result);
    py::gil_scoped_acquire gil;
    try {
        m_impl->jobs.Wait(m_impl->reload);
        if (!result->error.empty()) throw std::runtime_error(result->error);
        const auto scripts = ExecuteModules(*result->content);
        for (const auto& [name, prefab] : result->content->prefabs) {
            if (prefab.script) BehaviorClass(scripts, *prefab.script);
        }
        for (Entity entity : world.GetEntitiesWith<ScriptBehavior>()) {
            BehaviorClass(scripts, *world.GetComponent<ScriptBehavior>(entity));
        }
        m_impl->content = result->content;
        m_impl->status = "Scripts and prefabs reloaded";
        LOG_INFO(m_impl->status);
    } catch (const std::exception& error) {
        m_impl->status = error.what();
        LOG_ERROR(m_impl->status);
    }
    PyGC_Collect();
}

bool ScriptSystem::Start(World& world) {
    if (m_impl->play || world.GetEntitiesWith<ScriptBehavior>().empty()) return true;
    if (!m_impl->content || IsReloading()) return false;
    py::gil_scoped_acquire gil;
    try {
        auto play = std::make_unique<PlaySession>();
        play->scripts = ExecuteModules(*m_impl->content);
        play->editScene = std::make_unique<World>();
        world.CopySceneTo(*play->editScene);
        play->context = std::make_shared<ScriptContext>();
        play->context->world = &world;
        play->context->content = m_impl->content;
        play->context->keyQuery = m_impl->keyDown;
        m_impl->play = std::move(play);
        return true;
    } catch (const std::exception& error) {
        m_impl->status = error.what();
        LOG_ERROR(m_impl->status);
        return false;
    }
}

void ScriptSystem::Update(float dt) {
    if (!m_impl->play) return;
    ZoneScopedN("Script.Tick");
    auto& play = *m_impl->play;
    auto& world = *play.context->world;
    py::gil_scoped_acquire gil;
    for (Entity entity : world.GetEntitiesWith<ScriptBehavior>()) {
        const auto* component = world.GetComponent<ScriptBehavior>(entity);
        if (!component) continue;
        const auto source = component->file;
        auto [instance, created] = play.instances.try_emplace(entity);
        try {
            if (created) {
                ZoneScopedN("Script.OnStart");
                py::dict fields;
                for (const auto& [name, value] : component->fields) {
                    std::visit([&](const auto& field) { fields[py::str(name)] = py::cast(field); }, value);
                }
                instance->second = BehaviorClass(play.scripts, *component)(play.context, entity, fields);
                instance->second.cast<Behavior&>().OnStart();
            }
            if (instance->second && play.context->Alive(entity)) {
                ZoneScopedN("Script.OnUpdate");
                instance->second.cast<Behavior&>().OnUpdate(dt);
            }
        } catch (const py::error_already_set& error) {
            m_impl->status = PythonError(error, source);
            LOG_ERROR(m_impl->status);
            instance->second = py::object{};
        } catch (const std::exception& error) {
            m_impl->status = source + ":1: " + error.what();
            LOG_ERROR(m_impl->status);
            instance->second = py::object{};
        }
    }
    for (auto it = play.instances.begin(); it != play.instances.end();) {
        if (!play.context->Alive(it->first)) it = play.instances.erase(it);
        else ++it;
    }
}

void ScriptSystem::Stop() {
    if (!m_impl->play) return;
    py::gil_scoped_acquire gil;
    auto& play = *m_impl->play;
    play.context->world->SwapScene(*play.editScene);
    play.context->world = nullptr;
    m_impl->play.reset();
    PyGC_Collect();
}
