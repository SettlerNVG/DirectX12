#pragma once

#include "../ECS/Entity.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

class JobSystem;
using AudioPoint = std::array<float, 3>;

enum class AudioBus { Ambience, Sfx };

struct AudioSource {
    static constexpr float MinRadius = 0.1f;
    static constexpr float MaxRadius = 1e6f;

    std::string path;
    AudioBus bus = AudioBus::Sfx;
    bool spatial = true;
    bool loop = false;
    bool streaming = false;
    int priority = 1;
    float gain = 1;
    float radius = 10.0f;

    bool ValidRadius() const { return radius >= MinRadius && radius <= MaxRadius; }
    float DistanceGain(float distance) const {
        if (!spatial) return 1.0f;
        return distance < radius ? 1.0f - distance / radius : 0.0f;
    }
};

struct AudioStats {
    size_t voices = 0, clips = 0, streams = 0, pending = 0;
    size_t rejected = 0, stolen = 0, underruns = 0, blocked = 0;
    size_t bufferedFrames = 0, outputStarvations = 0;
    double mixMs = 0, streamSeconds = 0;
    float peak = 0, duckGain = 1;
};

// One stereo PCM stream. Backends own their queued buffers until the device consumes them.
class AudioOutput {
public:
    static constexpr size_t Rate = 48000, Frames = 1024, QueueDepth = 4;
    using Block = std::array<int16_t, Frames * 2>;
    virtual ~AudioOutput() = default;
    virtual size_t Queued() const = 0;
    virtual void Submit(const Block& block) = 0;
    virtual void Reset() = 0;
};

std::unique_ptr<AudioOutput> CreateAudioOutput();

class AudioEngine {
public:
    using Voice = uint64_t;
    static constexpr size_t VoiceLimit = 12;
    static constexpr size_t MaxClipFrames = AudioOutput::Rate * 10;
    explicit AudioEngine(JobSystem& jobs);
    ~AudioEngine();

    bool Initialize(std::unique_ptr<AudioOutput> output);
    void Shutdown();
    Voice Play(Entity owner, const AudioSource& source, AudioPoint position);
    void Stop(Voice voice);
    void StopOwner(Entity owner);
    void StopAll();
    void Move(Entity owner, AudioPoint position);
    void SetListener(AudioPoint position, AudioPoint right);
    void SetObstacle(AudioPoint center, AudioPoint halfExtents);
    void ClearObstacle();
    void SetVolume(AudioBus bus, float volume);
    float Volume(AudioBus bus) const;
    void SetEffects(bool lowPass, bool echo, bool ducking, bool occlusion);
    void Update();

    const AudioStats& Stats() const;
    const std::string& Error() const;
    bool Ready() const;
    bool Playing(Voice voice) const;
private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
