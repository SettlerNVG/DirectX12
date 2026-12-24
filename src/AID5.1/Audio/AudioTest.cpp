#include "AudioScene.h"
#include "../ECS/World.h"
#include "../Jobs/JobSystem.h"
#include "../Resources/CreateSceneEntity.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <thread>

namespace {
void Check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class TestOutput final : public AudioOutput {
public:
    size_t queued = 0;
    double left = 0, right = 0;
    bool lost = false;

    size_t Queued() const override {
        if (lost) throw std::runtime_error("Simulated device loss");
        return queued;
    }
    void Submit(const Block& block) override {
        Check(queued < QueueDepth, "Output overflow");
        ++queued;
        left = right = 0;
        for (size_t i = 0; i < Frames; ++i) {
            left += double(block[2 * i]) * block[2 * i];
            right += double(block[2 * i + 1]) * block[2 * i + 1];
        }
    }
    void Reset() override { queued = 0; }
};
}

void RunAudioTest() {
    JobSystem jobs({2, 2});
    AudioScene scene(jobs);
    auto& audio = scene.engine;
    auto output = std::make_unique<TestOutput>();
    auto& sink = *output;
    audio.Initialize(std::move(output));
    const auto path = std::filesystem::exists("Assets/Audio/Showcase.json") ?
        "Assets/Audio/Showcase.json" : "src/AID5.1/Assets/Audio/Showcase.json";
    const auto document = LoadSceneDocument(path);
    World world;
    Entity camera = NULL_ENTITY;
    for (const auto& item : document.entities) {
        const auto id = CreateSceneEntity(world, item);
        if (item.camera) camera = id;
    }
    const auto settle = [&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (audio.Stats().pending) {
            Check(std::chrono::steady_clock::now() < deadline, "Audio job timeout");
            audio.Update();
            std::this_thread::yield();
        }
    };
    const auto consume = [&](size_t blocks) {
        for (size_t i = 0; i < blocks; ++i) {
            if (i % 8 == 0) settle();
            sink.queued = AudioOutput::QueueDepth - 1;
            audio.Update();
        }
    };
    Check(!audio.Play(1, AudioSource{}, {}), "Empty path accepted");
    scene.Update(world, camera, true, 0, true, false);
    settle();
    consume(2);
    Check(audio.Stats().blocked == 1, "Gate did not occlude the beacon");
    scene.Update(world, camera, true, 0, false, true);
    settle();
    consume(2);
    Check(audio.Stats().blocked == 0 && audio.Stats().voices == 3 && audio.Stats().duckGain < .5f,
        "Expected three voices and ducking with gate open");
    scene.Stress(world);
    Check(audio.Stats().voices == AudioEngine::VoiceLimit && audio.Stats().rejected && audio.Stats().stolen,
        "Voice priority failed");
    scene.RemoveBeacon(world);
    consume(60);
    Check(audio.Stats().voices == 1 && audio.Stats().clips == 0, "Deleted beacon retained audio");
    consume(4000);
    Check(audio.Stats().streamSeconds > 80 && !audio.Stats().underruns && audio.Stats().bufferedFrames <= 48000 &&
        sink.left + sink.right > 0,
        "Streaming or loop failed");
    audio.SetVolume(AudioBus::Ambience, 0);
    consume(3);
    Check(sink.left == 0 && sink.right == 0, "Ambience mute failed");
    scene.Stop();
    for (int i = 0; i < 50; ++i) {
        scene.Update(world, camera, true, 0, false, false);
        scene.Stop();
        audio.Update();
    }
    settle();
    Check(!audio.Stats().streams && !audio.Stats().voices, "Stream leaked on restart");

    audio.SetListener({0, 0, 0}, {1, 0, 0});
    const auto pulse = document.entities.at(2).emitter.value().sound;
    auto invalid = pulse;
    invalid.gain = 2;
    Check(!audio.Play(1, invalid, {}), "Invalid gain accepted");
    const auto id = audio.Play(1, pulse, {4, 0, 0});
    settle();
    consume(3);
    Check(sink.left == 0 && sink.right > 0, "Right channel failed");
    audio.Move(1, {-4, 0, 0});
    consume(4);
    Check(sink.left > sink.right, "Left channel failed");
    audio.Stop(id);
    Check(!audio.Playing(id), "Stop failed");
    auto missing = pulse;
    missing.path += ".missing";
    audio.Play(1, missing, {});
    settle();
    Check(!audio.Error().empty() && !audio.Stats().voices, "Missing file not reported");
    audio.Play(1, pulse, {});
    sink.lost = true;
    audio.Update();
    Check(!audio.Ready() && !audio.Stats().voices, "Device loss failed");
    audio.Shutdown();
}
