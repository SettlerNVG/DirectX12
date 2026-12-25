#include "AudioScene.h"
#include "../ECS/World.h"
#include "../Jobs/JobSystem.h"
#include "../Resources/CreateSceneEntity.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <future>
#include <stdexcept>
#include <thread>

namespace {
void Check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class TestOutput final : public AudioOutput {
public:
    size_t queued = 0, silentBlocks = 0;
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
        if (left == 0 && right == 0) ++silentBlocks;
    }
    void Reset() override { queued = 0; }
};
}

void RunAudioTest() {
    JobSystem jobs({2, 1});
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
    const auto pulse = document.entities.at(2).emitter.value().sound;
    auto missing = pulse;
    missing.path += ".missing";
    const auto stolen = audio.Stats().stolen;
    const auto badVoice = audio.Play(scene.Beacon(), missing, {});
    Check(badVoice && audio.Stats().stolen == stolen, "Replaced a voice before loading");
    settle();
    Check(!audio.Playing(badVoice) && audio.Error().find(missing.path) != std::string::npos &&
        audio.Stats().voices == AudioEngine::VoiceLimit && audio.Stats().stolen == stolen,
        "Missing clip displaced a playing voice or was not reported");
    auto streamedPulse = pulse;
    streamedPulse.streaming = true;
    const auto replacement = audio.Play(scene.Beacon(), streamedPulse, {});
    Check(replacement && audio.Stats().stolen == stolen, "Replaced a voice before decoding");
    settle();
    Check(audio.Playing(replacement) && audio.Stats().stolen == stolen + 1 &&
        audio.Stats().voices == AudioEngine::VoiceLimit, "Ready clip did not replace a low priority voice");
    scene.RemoveBeacon(world);
    consume(60);
    Check(audio.Stats().voices == 1 && audio.Stats().clips == 0, "Deleted beacon retained audio");
    const auto silentBlocks = sink.silentBlocks;
    consume(4000);
    Check(audio.Stats().streamSeconds > 80 && !audio.Stats().underruns && audio.Stats().bufferedFrames <= 48000 &&
        sink.silentBlocks == silentBlocks,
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

    // Keep the single streaming worker busy until the cancelled reads fill the queue.
    audio.SetVolume(AudioBus::Ambience, .6f);
    JobGroup blocker;
    auto entered = std::make_shared<std::promise<void>>();
    std::promise<void> release;
    const auto resume = release.get_future().share();
    Check(jobs.Submit(blocker, [entered, resume] {
        entered->set_value();
        resume.wait();
    }, JobLane::Streaming, JobPriority::High), "Could not occupy streaming worker");
    Check(entered->get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready, "Worker timeout");
    for (size_t i = 0; i < 2 * AudioEngine::VoiceLimit; ++i) {
        scene.Update(world, camera, true, 0, false, false);
        scene.Stop();
    }
    scene.Update(world, camera, true, 0, false, false);
    Check(audio.Stats().pending == 2 * AudioEngine::VoiceLimit, "Loading queue overflow");
    release.set_value();
    jobs.Wait(blocker);
    settle();
    consume(3);
    Check(audio.Stats().voices == 1 && audio.Stats().streams == 1 && sink.left + sink.right > 0,
        "Rain did not resume after the loading queue drained");
    scene.Stop();

    // Keep the output queue full during decoding so each position measures the same PCM samples.
    const auto energy = [&](const AudioSource& source, AudioPoint position) {
        audio.StopAll();
        sink.queued = AudioOutput::QueueDepth;
        Check(audio.Play(1, source, position) != 0, "Spatial test playback failed");
        settle();
        consume(3);
        return sink.left + sink.right;
    };
    auto sound = pulse;
    sound.radius = 8;
    const double center = energy(sound, {});
    const double halfway = energy(sound, {0, 4, 0});
    Check(center > 0 && std::abs(halfway / center - .25) < .001, "Half radius must give half amplitude");
    Check(energy(sound, {0, 8, 0}) == 0 && energy(sound, {6, 8, 0}) == 0 &&
        audio.Stats().duckGain == 1, "Out-of-range audio leaked or ducked ambience");
    sound.spatial = false;
    const double background = energy(sound, {});
    Check(background > 0 && energy(sound, {100, 50, -100}) == background, "2D output changed with distance");
    audio.StopAll();
    sound.spatial = true;
    sound.loop = true;
    sound.streaming = true;
    audio.SetEffects(true, true, true, true);
    const auto loop = audio.Play(1, sound, {});
    settle();
    consume(14);
    Check(sink.left + sink.right > 0, "Silent loop inside sphere");
    const double beforeExit = audio.Stats().streamSeconds;
    audio.SetListener({0, 0, 8}, {1, 0, 0});
    consume(1);
    Check(sink.left + sink.right == 0, "Filter or echo leaked at the boundary");
    const auto muted = sink.silentBlocks;
    consume(24);
    Check(sink.silentBlocks == muted + 24 && audio.Playing(loop) && audio.Stats().streamSeconds > beforeExit,
        "Muted loop stopped or leaked beyond the sphere");
    audio.SetListener({0, 0, 1}, {1, 0, 0});
    consume(3);
    Check(sink.left + sink.right > 0, "Loop did not resume on re-entry");
    audio.StopAll();
    audio.SetEffects(false, false, true, true);

    audio.SetListener({0, 0, 0}, {1, 0, 0});
    auto invalid = pulse;
    invalid.radius = 0;
    Check(!audio.Play(1, invalid, {}), "Invalid radius accepted");
    invalid.radius = pulse.radius;
    invalid.gain = 2;
    Check(!audio.Play(1, invalid, {}), "Invalid gain accepted");
    const auto id = audio.Play(1, pulse, {4, 0, 0});
    settle();
    consume(3);
    Check(sink.left == 0 && sink.right > 0, "Right channel failed");
    audio.SetListener({0, 0, 0}, {-1, 0, 0});
    consume(4);
    Check(sink.left > sink.right, "Turning the listener did not reverse the stereo image");
    audio.SetListener({0, 0, 0}, {1, 0, 0});
    audio.Move(1, {-4, 0, 0});
    consume(4);
    Check(sink.left > sink.right, "Left channel failed");
    audio.Stop(id);
    Check(!audio.Playing(id), "Stop failed");
    audio.Play(1, missing, {});
    settle();
    Check(!audio.Error().empty() && !audio.Stats().voices, "Missing file not reported");
    audio.Play(1, pulse, {});
    sink.lost = true;
    audio.Update();
    Check(!audio.Ready() && !audio.Stats().voices, "Device loss failed");
    audio.Shutdown();
}
