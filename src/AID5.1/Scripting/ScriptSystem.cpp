#include "ScriptSystem.h"
#include <pybind11/embed.h>
#include <pybind11/stl.h>

#include "../Jobs/JobSystem.h"
#include "../Profiling/Profiler.h"
#include "../Resources/CreateSceneEntity.h"
#include "../Utils/Logger.h"
#include <Windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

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
    const auto packaged = executable.parent_path() / "ScriptAssets";
    for (const auto& start : {fs::current_path(), executable.parent_path()}) {
        for (auto dir = start; ; dir = dir.parent_path()) {
            for (const auto& candidate : {dir / "src/AID5.1/ScriptAssets", dir / "ScriptAssets"}) {
                if (candidate != packaged && fs::is_directory(candidate / "scripts")) return candidate;
            }
            if (dir == dir.parent_path()) break;
        }
    }
    return packaged;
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

using AssetFiles = std::map<fs::path, std::pair<fs::file_time_type, uintmax_t>>;

AssetFiles ScanAssets(const fs::path& root) {
    AssetFiles files;
    for (const auto& [directory, extension] : {std::pair{"scripts", ".py"}, std::pair{"prefabs", ".json"}}) {
        for (const auto& item : fs::directory_iterator(root / directory)) {
            if (item.path().extension() == extension && item.is_regular_file()) {
                files.emplace(item.path(), std::make_pair(item.last_write_time(), item.file_size()));
            }
        }
    }
    return files;
}

std::shared_ptr<const Content> ReadContent(const AssetFiles& files) {
    ZoneScopedN("Script.ReadAndValidate");
    auto content = std::make_shared<Content>();
    for (const auto& [file, stamp] : files) {
        const auto path = file.u8string();
        if (file.extension() == ".py") {
            if (stamp.second > 1024 * 1024) throw std::runtime_error(path + ":1: Python source exceeds 1 MiB");
            Content::Source source{path, std::string(static_cast<size_t>(stamp.second), '\0')};
            std::ifstream input(file, std::ios::binary);
            if (!input || !input.read(source.text.data(), static_cast<std::streamsize>(source.text.size()))) {
                throw std::ios_base::failure(path + ":1: could not read Python source");
            }
            content->scripts.emplace(file.filename().u8string(), std::move(source));
        } else {
            auto document = LoadSceneDocument(path);
            if (document.entities.size() != 1 || !document.entities.front().transform || document.entities.front().parent) {
                throw std::runtime_error(path + ":1: a prefab requires exactly one root entity with a transform");
            }
            content->prefabs.emplace(file.stem().u8string(), std::move(document.entities.front()));
        }
    }
    py::gil_scoped_acquire gil;
    for (const auto& [name, source] : content->scripts) Compile(source);
    return content;
}

struct BehaviorType {
    py::object type;
    ScriptBehavior binding;
};

struct ScriptModule {
    py::dict scope;
    std::map<std::string, BehaviorType> classes;
};

using Scripts = std::map<std::string, ScriptModule>;

ScriptModule ExecuteModule(const std::string& file, const Content::Source& source, const ScriptModule* previous) {
    ScriptModule script;
    script.scope["__name__"] = "aid_gameplay." + fs::u8path(file).stem().u8string();
    script.scope["__file__"] = source.path;
    try {
        py::module_::import("builtins").attr("exec")(Compile(source), script.scope);
        if (previous && script.scope.contains("__preserve_on_reload__")) {
            for (const auto& name : script.scope["__preserve_on_reload__"].cast<std::vector<std::string>>()) {
                const py::str key(name);
                if (script.scope.contains(key) && previous->scope.contains(key)) {
                    py::object current = script.scope[key];
                    py::object old = previous->scope[key];
                    if (Py_TYPE(current.ptr()) == Py_TYPE(old.ptr())) script.scope[key] = old;
                }
            }
        }
        const auto base = py::type::of<Behavior>();
        for (const auto& [key, value] : script.scope) {
            if (!py::isinstance<py::type>(value) || value.is(base) ||
                !PyType_IsSubtype(reinterpret_cast<PyTypeObject*>(value.ptr()), reinterpret_cast<PyTypeObject*>(base.ptr()))) continue;

            const auto name = key.cast<std::string>();
            const auto location = source.path + ":1: " + name;
            if (!PyCallable_Check(py::getattr(value, "on_start").ptr()) || !PyCallable_Check(py::getattr(value, "on_update").ptr())) {
                throw std::runtime_error(location + " must have callable on_start and on_update methods");
            }
            BehaviorType behavior{py::reinterpret_borrow<py::object>(value), {file, name, {}}};
            const auto defaults = py::getattr(value, "editor_fields", py::none());
            if (!defaults.is_none()) {
                if (!py::isinstance<py::dict>(defaults)) throw std::runtime_error(location + ".editor_fields must be a dict");
                for (const auto& [field, initial] : defaults.cast<py::dict>()) {
                    if (!py::isinstance<py::str>(field)) throw std::runtime_error(location + ".editor_fields requires string keys");
                    auto fieldName = field.cast<std::string>();
                    if (py::isinstance<py::bool_>(initial)) behavior.binding.fields.emplace(fieldName, initial.cast<bool>());
                    else if (py::isinstance<py::str>(initial)) behavior.binding.fields.emplace(fieldName, initial.cast<std::string>());
                    else if ((py::isinstance<py::int_>(initial) || py::isinstance<py::float_>(initial)) && std::isfinite(initial.cast<double>())) {
                        behavior.binding.fields.emplace(fieldName, initial.cast<double>());
                    } else throw std::runtime_error(location + ".editor_fields has an invalid value for " + fieldName);
                }
            }
            script.classes.emplace(name, std::move(behavior));
        }
    } catch (const py::error_already_set& error) {
        throw std::runtime_error(PythonError(error, source.path));
    }
    return script;
}

const BehaviorType& FindBehavior(const Scripts& scripts, const ScriptBehavior& component) {
    const auto script = scripts.find(component.file);
    if (script == scripts.end()) throw std::runtime_error(component.file + ":1: script not found");
    const auto behavior = script->second.classes.find(component.className);
    if (behavior == script->second.classes.end()) {
        throw std::runtime_error(component.file + ":1: " + component.className + " must extend aid_engine.Behavior");
    }
    return behavior->second;
}

void ValidateBindings(const Scripts& scripts, const World& world) {
    for (Entity entity : world.GetAllEntities()) {
        if (const auto* bindings = world.GetComponent<ScriptBehaviors>(entity)) {
            for (const auto& behavior : *bindings) FindBehavior(scripts, behavior);
        }
    }
}

py::dict BuildFields(const BehaviorType& type, const ScriptBehavior& binding) {
    py::dict fields;
    for (const auto* values : {&type.binding.fields, &binding.fields}) {
        for (const auto& [name, value] : *values) {
            std::visit([&](const auto& field) { fields[py::str(name)] = py::cast(field); }, value);
        }
    }
    return fields;
}

struct ReloadResult {
    std::optional<AssetFiles> files;
    std::shared_ptr<const Content> content;
    std::string error;
};

struct RunningBehavior {
    py::object instance;
    bool failed = false;
};

struct PlaySession {
    std::shared_ptr<ScriptContext> context;
    std::unique_ptr<World> editScene;
    Scripts scripts;
    std::unordered_map<Entity, std::vector<RunningBehavior>> instances;
};

Scripts ExecuteModules(const Content& content, const PlaySession* play = nullptr) {
    py::module_::import("aid_engine");
    Scripts scripts;
    for (const auto& [file, source] : content.scripts) {
        const ScriptModule* previous = nullptr;
        if (play) {
            const auto old = play->context->content->scripts.find(file);
            if (old != play->context->content->scripts.end()) {
                previous = &play->scripts.at(file);
                if (old->second.text == source.text) {
                    scripts.emplace(file, *previous);
                    continue;
                }
            }
        }
        scripts.emplace(file, ExecuteModule(file, source, previous));
    }
    return scripts;
}

std::map<std::string, py::object> Slots(const py::object& instance) {
    std::map<std::string, py::object> slots;
    for (auto type : py::type::of(instance).attr("__mro__")) {
        for (const auto& [name, value] : py::dict(type.attr("__dict__"))) {
            if (Py_TYPE(value.ptr()) == &PyMemberDescr_Type) {
                slots.emplace(name.cast<std::string>(), py::reinterpret_borrow<py::object>(value));
            }
        }
    }
    return slots;
}

py::object MigrateBehavior(const py::object& old, const BehaviorType& type, const ScriptBehavior& binding) {
    const auto& previous = old.cast<Behavior&>();
    auto fields = BuildFields(type, binding);
    for (const auto& [name, value] : previous.fields) {
        if (!fields.contains(name) || Py_TYPE(fields[name].ptr()) == Py_TYPE(value.ptr())) fields[name] = value;
    }
    const auto base = py::type::of<Behavior>();
    auto replacement = base.attr("__new__")(type.type);
    base.attr("__init__")(replacement, previous.engine, previous.entity, fields);

    // Both lifecycle callbacks can affect the world. Migrate data without calling them again.
    auto oldState = py::getattr(old, "__dict__", py::none());
    auto newState = py::getattr(replacement, "__dict__", py::none());
    if (!oldState.is_none() && !newState.is_none()) newState.attr("update")(oldState);

    const auto oldSlots = Slots(old);
    for (const auto& [name, descriptor] : Slots(replacement)) {
        const auto slot = oldSlots.find(name);
        if (slot == oldSlots.end()) continue;
        try {
            auto value = slot->second.attr("__get__")(old, py::type::of(old));
            descriptor.attr("__set__")(replacement, value);
        } catch (const py::error_already_set& error) {
            if (!error.matches(PyExc_AttributeError)) throw;
        }
    }
    return replacement;
}

auto MigrateInstances(const Scripts& scripts, const PlaySession& play, const World& world) {
    auto instances = play.instances;
    for (auto& [entity, running] : instances) {
        const auto* bindings = world.GetComponent<ScriptBehaviors>(entity);
        if (!bindings) continue;
        for (size_t index = 0; index < bindings->size() && index < running.size(); ++index) {
            const auto& binding = (*bindings)[index];
            if (scripts.at(binding.file).scope.is(play.scripts.at(binding.file).scope)) continue;
            auto& behavior = running[index];
            if (behavior.instance) {
                try { behavior.instance = MigrateBehavior(behavior.instance, FindBehavior(scripts, binding), binding); }
                catch (const py::error_already_set& error) {
                    throw std::runtime_error(PythonError(error, binding.file));
                }
            }
            behavior.failed = false;
        }
    }
    return instances;
}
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
    std::optional<AssetFiles> scanned;
    std::chrono::steady_clock::time_point nextScan;
    bool reloadRequested = false;
    bool manualReload = false;
    std::shared_ptr<const Content> content;
    std::unique_ptr<PlaySession> play;
    std::vector<std::string> sourceFiles;
    ScriptBehaviors assets;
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
const std::vector<std::string>& ScriptSystem::SourceFiles() const { return m_impl->sourceFiles; }
const ScriptBehaviors& ScriptSystem::Assets() const { return m_impl->assets; }
const std::string& ScriptSystem::ReloadStatus() const { return m_impl->status; }
const std::string& ScriptSystem::GameStatus() const { return m_impl->play ? m_impl->play->context->status : m_impl->empty; }
bool ScriptSystem::IsReloading() const { return m_impl->reloadRequested || m_impl->manualReload; }

void ScriptSystem::RequestReload() {
    m_impl->reloadRequested = true;
}

void ScriptSystem::PumpReload(World& world) {
    auto& impl = *m_impl;
    if (impl.result) {
        if (!impl.reload.IsComplete()) return;
        const auto result = std::move(impl.result);
        const bool manual = std::exchange(impl.manualReload, false);
        impl.jobs.Wait(impl.reload);
        if (result->files) {
            impl.sourceFiles.clear();
            for (const auto& [path, stamp] : *result->files) {
                if (path.extension() == ".py") impl.sourceFiles.push_back(path.filename().u8string());
            }
            impl.scanned = std::move(result->files);
        } else if (manual) impl.scanned.reset();
        const auto reportError = [&](const std::string& message) {
            if (impl.status == message) return;
            impl.status = message;
            LOG_ERROR(impl.status);
        };
        if (!result->error.empty()) reportError(result->error);
        if (result->content) {
            ZoneScopedN("Script.ApplyReload");
            py::gil_scoped_acquire gil;
            auto* play = impl.play.get();
            // Superseded Python objects can run finalizers as references are released.
            if (play) play->context->world = nullptr;
            try {
                auto scripts = ExecuteModules(*result->content, play);
                ValidateBindings(scripts, world);
                for (const auto& [name, prefab] : result->content->prefabs) {
                    for (const auto& behavior : prefab.scripts) FindBehavior(scripts, behavior);
                }

                ScriptBehaviors assets;
                for (const auto& [file, module] : scripts) {
                    for (const auto& [name, behavior] : module.classes) assets.push_back(behavior.binding);
                }

                if (play) {
                    ValidateBindings(scripts, *play->editScene);
                    auto instances = MigrateInstances(scripts, *play, world);
                    play->instances.swap(instances);
                    play->scripts.swap(scripts);
                    play->context->content = result->content;
                }
                impl.content = result->content;
                impl.assets.swap(assets);
                impl.status = play ? "Hot reload applied in Play" : "Scripts and prefabs reloaded";
                LOG_INFO(impl.status);
            } catch (const std::exception& error) {
                reportError(error.what());
            }
            PyGC_Collect();
            if (play) play->context->world = &world;
        }
    }

    const auto now = std::chrono::steady_clock::now();
    if (!impl.reloadRequested && now < impl.nextScan) return;
    const bool manual = std::exchange(impl.reloadRequested, false);
    impl.nextScan = now + std::chrono::milliseconds(500);
    impl.reload = JobGroup{};
    const auto result = std::make_shared<ReloadResult>();
    if (!impl.jobs.Submit(impl.reload, [result, root = impl.root, previous = manual ? std::nullopt : impl.scanned] {
        try {
            auto files = ScanAssets(root);
            if (previous && *previous == files) return;
            result->files = std::move(files);
            result->content = ReadContent(*result->files);
            if (ScanAssets(root) != *result->files) {
                result->files.reset();
                result->content.reset();
            }
        } catch (const std::exception& error) {
            result->content.reset();
            if (dynamic_cast<const std::ios_base::failure*>(&error) || dynamic_cast<const fs::filesystem_error*>(&error)) {
                result->files.reset();
            }
            result->error = error.what();
        }
    }, JobLane::Streaming, manual ? JobPriority::High : JobPriority::Normal)) return;
    impl.result = result;
    impl.manualReload = manual;
    if (manual) impl.status = "Reading and validating scripts...";
}

bool ScriptSystem::Start(World& world) {
    if (m_impl->play) return true;
    if (IsReloading()) return false;
    if (!m_impl->content) return world.GetEntitiesWith<ScriptBehaviors>().empty();
    py::gil_scoped_acquire gil;
    try {
        auto play = std::make_unique<PlaySession>();
        play->scripts = ExecuteModules(*m_impl->content);
        ValidateBindings(play->scripts, world);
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
    for (Entity entity : world.GetEntitiesWith<ScriptBehaviors>()) {
        const auto* bindings = world.GetComponent<ScriptBehaviors>(entity);
        if (!bindings) continue;
        auto& running = play.instances.try_emplace(entity, bindings->size()).first->second;
        for (size_t index = 0; index < running.size() && play.context->Alive(entity); ++index) {
            auto& behavior = running[index];
            if (behavior.failed) continue;
            const auto& binding = (*bindings)[index];
            const auto source = binding.file;
            try {
                if (!behavior.instance) {
                    ZoneScopedN("Script.OnStart");
                    const auto& type = FindBehavior(play.scripts, binding);
                    auto instance = type.type(play.context, entity, BuildFields(type, binding));
                    instance.cast<Behavior&>().OnStart();
                    behavior.instance = std::move(instance);
                }
                if (play.context->Alive(entity)) {
                    ZoneScopedN("Script.OnUpdate");
                    behavior.instance.cast<Behavior&>().OnUpdate(dt);
                }
                continue;
            } catch (const py::error_already_set& error) {
                m_impl->status = PythonError(error, source);
            } catch (const std::exception& error) {
                m_impl->status = error.what();
            }
            behavior.failed = true;
            LOG_ERROR(m_impl->status);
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
