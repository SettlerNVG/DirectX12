#include "SceneLoader.h"
#include "../Rendering/MaterialJson.h"
#include "../Rendering/RenderPreparation.h"
#include "../Profiling/Profiler.h"
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_map>

namespace {
using Json = nlohmann::json;
template<size_t N> std::array<float, N> Vector(const Json& object, const char* field, std::array<float, N> fallback) {
    if (!object.contains(field)) return fallback;
    const auto& value = object.at(field);
    if (!value.is_array() || value.size() != N) throw std::runtime_error(std::string("Invalid scene vector: ") + field);
    for (size_t i = 0; i < N; ++i) {
        fallback[i] = value[i].get<float>();
        if (!std::isfinite(fallback[i])) throw std::runtime_error("Non-finite scene value");
    }
    return fallback;
}
float Number(const Json& object, const char* field, float fallback) {
    const float value = object.value(field, fallback);
    if (!std::isfinite(value)) throw std::runtime_error(std::string("Invalid scene number: ") + field);
    return value;
}

std::string ResourcePath(const Json& object, const char* key, const std::filesystem::path& base) {
    const auto value = object.value(key, std::string{});
    if (value.empty()) return value;
    auto resource = std::filesystem::u8path(value);
    return (resource.is_absolute() ? resource : base / resource).lexically_normal().u8string();
}

std::optional<MaterialOverrides> ReadInstance(const Json& object, const std::filesystem::path& base) {
    if (!object.contains("instance")) return std::nullopt;
    return ReadMaterialOverrides(object.at("instance"), base);
}

ScriptBehavior ReadBehavior(const Json& script) {
    ScriptBehavior behavior{script.at("file").get<std::string>(), script.at("class").get<std::string>(), {}};
    if (behavior.file.empty() || behavior.className.empty()) throw std::runtime_error("Script requires file and class");
    const auto fields = script.value("fields", Json::object());
    if (!fields.is_object()) throw std::runtime_error("Script fields must be an object");
    for (const auto& [key, value] : fields.items()) {
        if (value.is_boolean()) behavior.fields.emplace(key, value.get<bool>());
        else if (value.is_string()) behavior.fields.emplace(key, value.get<std::string>());
        else if (value.is_number() && std::isfinite(value.get<double>())) behavior.fields.emplace(key, value.get<double>());
        else throw std::runtime_error("Invalid script field: " + key);
    }
    return behavior;
}
}
SceneDocument LoadSceneDocument(const std::string& path, const CancelCheck& cancelled) {
    ZoneScopedN("Scene.ReadAndParse");
    std::ifstream file(std::filesystem::u8path(path), std::ios::binary | std::ios::ate);
    if (!file) throw std::runtime_error("Cannot open scene: " + path);
    const auto length = file.tellg();
    if (length <= 0 || length > 32 * 1024 * 1024) throw std::runtime_error("Scene exceeds 32 MiB limit or is empty");
    std::string text(static_cast<size_t>(length), '\0'); file.seekg(0);
    for (size_t offset = 0; offset < text.size();) {
        if (cancelled && cancelled()) throw std::runtime_error("Scene load cancelled");
        const size_t count = (std::min)(size_t{65536}, text.size() - offset);
        if (!file.read(text.data() + offset, static_cast<std::streamsize>(count))) throw std::runtime_error("Scene read failed");
        offset += count;
    }
    auto root = Json::parse(text, [&](int depth, Json::parse_event_t, Json&) {
        if (depth > 64) throw std::runtime_error("Scene JSON nesting exceeds 64 levels");
        if (cancelled && cancelled()) throw std::runtime_error("Scene load cancelled");
        return true;
    });
    const auto& entities = root.at("entities");
    if (!entities.is_array() || entities.size() > 30000) throw std::runtime_error("Invalid scene entity array or more than 30000 entities");
    SceneDocument document;
    if (const auto name = root.find("scene"); name != root.end() && name->is_string()) document.name = name->get<std::string>();
    document.entities.reserve(entities.size());
    std::unordered_map<uint32_t, size_t> indices;
    const auto base = std::filesystem::absolute(std::filesystem::u8path(path)).parent_path();
    for (const auto& object : entities) {
        if (cancelled && cancelled()) throw std::runtime_error("Scene load cancelled");
        SceneEntityData entity; entity.id = object.value("id", static_cast<uint32_t>(document.entities.size() + 1));
        if (!entity.id || !indices.emplace(entity.id, document.entities.size()).second) throw std::runtime_error("Duplicate or zero scene entity ID");
        entity.tag = object.value("tag", std::string{"Unnamed"});
        if (object.contains("transform")) {
            const auto& t = object.at("transform"); SceneTransform transform;
            transform.position = Vector(t, "position", transform.position); transform.rotation = Vector(t, "rotation", transform.rotation); transform.scale = Vector(t, "scale", transform.scale);
            entity.transform = transform;
        }
        if (object.contains("meshRenderer")) {
            const auto& m = object.at("meshRenderer"); SceneMesh mesh;
            mesh.primitive = m.value("primitiveType", 0); if (mesh.primitive < 0 || mesh.primitive > 2) throw std::runtime_error("Invalid primitive type");
            mesh.visible = m.value("visible", true); mesh.color = Vector(m, "color", mesh.color);
            mesh.mesh = ResourcePath(m, "meshAssetPath", base);
            mesh.texture = ResourcePath(m, "textureAssetPath", base);
            mesh.shader = ResourcePath(m, "shaderAssetPath", base);
            mesh.material = ResourcePath(m, "materialAssetPath", base);
            mesh.instance = ReadInstance(m, base);
            if (const auto layers = m.find("layers"); layers != m.end()) {
                if (!layers->is_array()) throw std::runtime_error("Expected a material layer array");
                for (const auto& data : *layers) {
                    if (!data.is_object()) throw std::runtime_error("Invalid material layer");
                    MaterialLayer layer;
                    layer.materialAssetPath = ResourcePath(data, "materialAssetPath", base);
                    layer.opacity = Number(data, "opacity", layer.opacity);
                    layer.instance = ReadInstance(data, base);
                    if (layer.materialAssetPath.empty() && (!layer.instance || !layer.instance->albedo ||
                        layer.instance->albedo->empty())) throw std::runtime_error("Missing material or texture for layer");
                    if (layer.opacity < 0 || layer.opacity > 1) throw std::runtime_error("Invalid layer opacity");
                    mesh.layers.push_back(std::move(layer));
                }
            }
            entity.mesh = std::move(mesh);
        }
        if (object.contains("rigidbody")) {
            const auto& r = object.at("rigidbody"); SceneRigidbody rb; rb.mass = Number(r, "mass", 1);
            if (rb.mass <= 0) throw std::runtime_error("Rigidbody mass must be positive");
            rb.gravity = r.value("useGravity", true); rb.kinematic = r.value("isKinematic", false); rb.velocity = Vector(r, "velocity", rb.velocity); entity.rigidbody = rb;
        }
        if (object.contains("collider")) {
            const auto& c = object.at("collider"); SceneCollider collider; collider.type = c.value("type", 0);
            if (collider.type < 0 || collider.type > 1) throw std::runtime_error("Invalid collider type");
            collider.trigger = c.value("isTrigger", false); collider.halfExtents = Vector(c, "halfExtents", collider.halfExtents); collider.offset = Vector(c, "offset", collider.offset); entity.collider = collider;
        }
        if (object.contains("camera")) {
            const auto& c = object.at("camera"); SceneCamera camera;
            camera.fov = Number(c, "fov", camera.fov); camera.nearPlane = Number(c, "nearPlane", camera.nearPlane); camera.farPlane = Number(c, "farPlane", camera.farPlane);
            camera.aspect = Number(c, "aspectRatio", camera.aspect); camera.yaw = Number(c, "yaw", camera.yaw); camera.pitch = Number(c, "pitch", camera.pitch); camera.active = c.value("isActive", true);
            if (camera.fov <= 0 || camera.fov >= 3.141593f || camera.nearPlane <= 0 || camera.farPlane <= camera.nearPlane || camera.aspect <= 0) throw std::runtime_error("Invalid camera projection");
            if (!entity.transform) entity.transform = SceneTransform{};
            entity.camera = camera; document.hasCamera |= camera.active;
        }
        if (object.contains("audio")) {
            const auto& audio = object.at("audio");
            auto& emitter = entity.emitter.emplace();
            auto& sound = emitter.sound;
            sound.path = ResourcePath(audio, "path", base);
            sound.loop = audio.value("loop", false);
            sound.spatial = audio.value("spatial", true);
            sound.radius = Number(audio, "radius", sound.radius);
            sound.streaming = audio.value("streaming", false);
            sound.gain = Number(audio, "gain", 1);
            if (const auto priority = audio.find("priority"); priority != audio.end()) {
                if (!priority->is_number_integer() || *priority < 0 || *priority > 3)
                    throw std::runtime_error("Audio priority must be an integer from 0 to 3: " + entity.tag);
                sound.priority = priority->get<int>();
            }
            const auto bus = audio.value("bus", "sfx");
            if (bus == "ambience") sound.bus = AudioBus::Ambience;
            else if (bus != "sfx") throw std::runtime_error("Unknown audio bus: " + bus);
            const auto action = audio.value("action", "start");
            if (action == "pulse") emitter.action = AudioEmitter::Action::Pulse;
            else if (action == "gate") emitter.action = AudioEmitter::Action::Gate;
            else if (action != "start") throw std::runtime_error("Unknown audio action: " + action);
            if (!entity.transform || sound.path.empty() || sound.path.find('\0') != std::string::npos ||
                sound.gain < 0 || sound.gain > 1 || !sound.ValidRadius())
                throw std::runtime_error("Invalid audio emitter: " + entity.tag);
        }
        entity.audioGate = object.value("audioGate", false);
        if (entity.audioGate && !entity.transform) throw std::runtime_error("Audio gate requires a transform");
        if (object.contains("hierarchy")) entity.parent = object.at("hierarchy").value("parent", 0u);
        if (const auto scripts = object.find("scripts"); scripts != object.end()) {
            if (!scripts->is_array() || object.contains("script")) throw std::runtime_error("Invalid scripts array");
            for (const auto& script : *scripts) entity.scripts.push_back(ReadBehavior(script));
        } else if (const auto script = object.find("script"); script != object.end()) {
            entity.scripts.push_back(ReadBehavior(*script));
        }
        document.entities.push_back(std::move(entity));
    }
    std::vector<RenderSnapshot> hierarchy(document.entities.size());
    for (size_t i = 0; i < document.entities.size(); ++i) {
        const auto parent = document.entities[i].parent;
        if (!parent) continue;
        const auto found = indices.find(parent);
        if (found == indices.end()) throw std::runtime_error("Scene parent is missing");
        hierarchy[i].parent = static_cast<int32_t>(found->second);
    }
    BuildHierarchyLevels(hierarchy);
    return document;
}
