#include "AudioEngine.h"
#include "../Jobs/JobSystem.h"
#include "../Profiling/Profiler.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {
using Frame = std::array<float, 2>;
constexpr size_t Chunk = AudioOutput::Rate / 2;
constexpr size_t Fade = 240;

uint32_t Read32(const uint8_t* b) {
    return uint32_t(b[0]) | uint32_t(b[1]) << 8 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 24;
}

class WaveReader {
    std::ifstream file;
    uint64_t dataOffset = 0;
    size_t channels = 0, cursor = 0;
    void Read(void* dst, size_t count) {
        if (!file.read(static_cast<char*>(dst), static_cast<std::streamsize>(count)))
            throw std::runtime_error("Truncated WAV");
    }
public:
    size_t frames = 0;

    explicit WaveReader(const std::string& path)
        : file(std::filesystem::u8path(path), std::ios::binary | std::ios::ate) {
        if (!file) throw std::runtime_error("Cannot open WAV");
        const auto length = file.tellg();
        file.seekg(0);
        uint8_t header[12];
        Read(header, sizeof(header));
        const uint64_t end = uint64_t(Read32(header + 4)) + 8;
        if (std::memcmp(header, "RIFF", 4) || std::memcmp(header + 8, "WAVE", 4) ||
            end > static_cast<uint64_t>(length) || end < 12)
            throw std::runtime_error("Invalid RIFF/WAVE header");
        uint64_t offset = 12;
        size_t bytes = 0;
        for (size_t i = 0; offset + 8 <= end && i < 256; ++i) {
            file.seekg(static_cast<std::streamoff>(offset));
            Read(header, 8);
            const uint32_t size = Read32(header + 4);
            offset += 8;
            if (offset + size > end) throw std::runtime_error("Invalid WAV chunk size");
            if (!std::memcmp(header, "fmt ", 4)) {
                if (size < 16 || channels) throw std::runtime_error("Invalid WAV format chunk");
                uint8_t format[16];
                Read(format, sizeof(format));
                channels = format[2] | size_t(format[3]) << 8;
                if (format[0] != 1 || format[1] || (channels != 1 && channels != 2) ||
                    Read32(format + 4) != AudioOutput::Rate || Read32(format + 8) != AudioOutput::Rate * channels * 2 ||
                    format[12] != channels * 2 || format[13] || format[14] != 16 || format[15])
                    throw std::runtime_error("Expected mono or stereo PCM16 at 48000 Hz");
            } else if (!std::memcmp(header, "data", 4)) {
                dataOffset = offset;
                bytes = size;
            }
            if (channels && dataOffset) break;
            offset += size + (size & 1u);
        }
        if (!channels || !bytes || bytes % (channels * 2)) throw std::runtime_error("Missing or incomplete PCM data");
        frames = bytes / (channels * 2);
        file.seekg(static_cast<std::streamoff>(dataOffset));
    }

    std::vector<Frame> Decode(bool streaming, bool loop, const std::atomic<bool>& cancel) {
        ZoneScopedN("Audio.Decode");
        if (!streaming && frames > AudioEngine::MaxClipFrames) throw std::runtime_error("Clip over 10 s requires streaming");
        const size_t count = streaming ? std::min(frames, Chunk) : frames;
        std::vector<Frame> result;
        result.reserve(count);
        std::array<int16_t, 4096> pcm{};
        while (result.size() < count && !cancel.load(std::memory_order_relaxed)) {
            if (cursor == frames) {
                if (!loop) break;
                file.seekg(static_cast<std::streamoff>(dataOffset));
                cursor = 0;
            }
            const size_t n = std::min({count - result.size(), frames - cursor, pcm.size() / channels});
            Read(pcm.data(), n * channels * 2);
            for (size_t i = 0; i < n; ++i) {
                const size_t index = i * channels;
                const float fade = std::min({1.f, float(cursor + i) / Fade, float(frames - cursor - i - 1) / Fade});
                result.push_back({pcm[index] * fade / 32768.f, pcm[index + channels - 1] * fade / 32768.f});
            }
            cursor += n;
        }
        return result;
    }
};

// A single producer writes only the staging block. The mixer takes it after group completion.
struct Clip {
    JobGroup job;
    std::atomic<bool> cancelled{false};
    std::unique_ptr<WaveReader> reader;
    std::vector<Frame> samples, staged;
    std::string path, error;
    bool streaming = false, loop = false, loading = false;
    size_t total = 0;
    bool failed = false;

    void Request(JobSystem& jobs) {
        if (loading || failed) return;
        loading = true;
        job = JobGroup{};
        try {
            if (!jobs.Submit(job, [this] {
                if (cancelled.load()) return;
                if (!reader) reader = std::make_unique<WaveReader>(path);
                staged = reader->Decode(streaming, loop, cancelled);
            }, JobLane::Streaming, JobPriority::High))
                throw std::runtime_error("Streaming workers unavailable");
        } catch (const std::exception& e) {
            loading = false;
            failed = true;
            error = e.what();
        }
    }

    void Pump(JobSystem& jobs) {
        if (!loading || !job.IsComplete()) return;
        loading = false;
        try {
            jobs.Wait(job);
            total = reader->frames;
            if (samples.empty()) samples.swap(staged);
            if (!streaming) reader.reset();
        } catch (const std::exception& e) {
            failed = true;
            error = e.what();
        }
    }
};

bool Finite(AudioPoint p) {
    return std::all_of(p.begin(), p.end(), [](float v) { return std::isfinite(v) && std::abs(v) <= 1e6f; });
}

bool Intersects(AudioPoint a, AudioPoint b, AudioPoint center, AudioPoint half) {
    float first = 0, last = 1;
    for (size_t i = 0; i < 3; ++i) {
        const float delta = b[i] - a[i];
        const float lower = center[i] - half[i] - a[i], upper = center[i] + half[i] - a[i];
        if (std::abs(delta) < 1e-6f) {
            if (lower > 0 || upper < 0) return false;
            continue;
        }
        first = std::max(first, std::min(lower / delta, upper / delta));
        last = std::min(last, std::max(lower / delta, upper / delta));
        if (first > last) return false;
    }
    return true;
}

struct EchoLine {
    std::array<Frame, AudioOutput::Rate / 5> samples{};
    size_t index = 0, remaining = 0;
    float wet = 0;
};

struct VoiceState {
    AudioEngine::Voice id;
    Entity owner;
    AudioSource source;
    AudioPoint position;
    std::shared_ptr<Clip> clip;
    size_t index = 0;
    uint64_t played = 0;
    Frame gain{}, filter{}, low{};
    std::unique_ptr<EchoLine> delay;
    bool done = false;

    void Stop() {
        done = true;
        delay.reset();
    }
};

auto LowestPriority(std::vector<VoiceState>& voices) {
    return std::min_element(voices.begin(), voices.end(),
        [](const auto& a, const auto& b) { return a.source.priority < b.source.priority; });
}
}

struct AudioEngine::Impl {
    enum class Admission { Started, Waiting, Rejected };

    explicit Impl(JobSystem& pool) : jobs(pool) {}
    JobSystem& jobs;
    std::unique_ptr<AudioOutput> output;
    std::vector<VoiceState> voices;
    // Finished clips can still have an echo. Keep its position without occupying a voice or retaining the clip.
    std::vector<VoiceState> tails;
    // Requests waiting for a loading slot or for a replacement clip to finish decoding.
    std::vector<VoiceState> waiting;
    std::vector<std::shared_ptr<Clip>> clips;
    Voice next = 1;
    AudioStats stats;
    std::string error;
    AudioPoint listener{}, right{1, 0, 0}, center{}, half{};
    bool obstacle = false, lowPass = false, echo = false, duck = true, occlusion = true;
    float ambience = .6f, sfx = .8f;
    bool submitted = false;

    std::shared_ptr<Clip> Load(const AudioSource& source) {
        if (!source.streaming) {
            for (const auto& clip : clips) {
                if (!clip->streaming && !clip->cancelled.load() && clip->path == source.path)
                    return clip;
            }
        }
        // Cancelled reads still own their buffers until the workers finish.
        if (clips.size() >= 2 * VoiceLimit) return {};
        auto clip = std::make_shared<Clip>();
        clip->path = source.path;
        clip->streaming = source.streaming;
        clip->loop = source.loop;
        clips.push_back(clip);
        clip->Request(jobs);
        return clip;
    }

    Admission TryStart(VoiceState& request) {
        auto victim = voices.end();
        if (voices.size() >= VoiceLimit) {
            victim = LowestPriority(voices);
            if (victim->source.priority >= request.source.priority) {
                ++stats.rejected;
                return Admission::Rejected;
            }
        }
        if (!request.clip) request.clip = Load(request.source);
        if (!request.clip) return Admission::Waiting;
        if (request.clip->failed) {
            error = request.clip->path + ": " + request.clip->error;
            return Admission::Rejected;
        }
        if (victim != voices.end()) {
            // Only replace a working voice once the new clip has playable samples.
            if (!request.clip->total) return Admission::Waiting;
            voices.erase(victim);
            ++stats.stolen;
        }
        voices.push_back(std::move(request));
        return Admission::Started;
    }

    template<class Action>
    void ForEachVoice(Action action) {
        for (auto& voice : voices) action(voice);
        for (auto& voice : waiting) action(voice);
        for (auto& tail : tails) action(tail);
    }

    void Collect() {
        tails.erase(std::remove_if(tails.begin(), tails.end(), [](const auto& v) { return !v.delay; }), tails.end());
        for (auto& voice : voices) {
            if (!voice.done || !voice.delay) continue;
            voice.clip.reset();
            if (tails.size() == VoiceLimit) tails.erase(tails.begin());
            tails.push_back(std::move(voice));
        }
        for (auto* list : {&voices, &waiting})
            list->erase(std::remove_if(list->begin(), list->end(), [](const auto& v) { return v.done; }), list->end());
        clips.erase(std::remove_if(clips.begin(), clips.end(), [](const auto& clip) {
            if (clip.use_count() > 1) return false;
            clip->cancelled.store(true);
            return !clip->loading || clip->job.IsComplete();
        }), clips.end());
        stats.voices = voices.size();
        stats.streams = stats.clips = stats.pending = stats.bufferedFrames = 0;
        stats.streamSeconds = 0;
        for (const auto& clip : clips) {
            if (clip->streaming) ++stats.streams;
            else ++stats.clips;
            if (clip->loading) ++stats.pending;
        }
        for (const auto& voice : voices) {
            if (!voice.source.streaming) continue;
            const auto& clip = *voice.clip;
            stats.streamSeconds = std::max(stats.streamSeconds, double(voice.played) / AudioOutput::Rate);
            stats.bufferedFrames += clip.samples.size() - voice.index + (clip.loading ? 0 : clip.staged.size());
        }
    }

    void Pump() {
        for (auto& clip : clips) {
            if (clip->cancelled.load()) continue;
            clip->Pump(jobs);
            if (clip->failed) error = clip->path + ": " + clip->error;
        }
        for (auto& v : voices) {
            auto& clip = *v.clip;
            if (clip.failed) v.Stop();
            if (clip.streaming && clip.total && !clip.loading && clip.staged.empty() &&
                (clip.loop || v.played + clip.samples.size() - v.index < clip.total))
                clip.Request(jobs);
        }
        Collect();
        if (waiting.empty()) return;
        // Re-evaluate the priority against the current voices, including any that ended during I/O.
        for (auto& request : waiting) request.done = TryStart(request) != Admission::Waiting;
        Collect();
    }

    bool MixVoice(VoiceState& voice, std::array<Frame, AudioOutput::Frames>& bus) {
        const bool playingClip = !voice.done && voice.clip && voice.clip->total;
        if (!playingClip && !voice.delay) return false;
        const auto& source = voice.source;
        float gain = source.gain * (source.bus == AudioBus::Ambience ? ambience : sfx);
        Frame target{gain, gain};
        bool blocked = false;
        bool inRange = true;
        if (source.spatial) {
            float squared = 0, side = 0;
            for (size_t i = 0; i < 3; ++i) {
                const float delta = voice.position[i] - listener[i];
                squared += delta * delta;
                side += delta * right[i];
            }
            const float distance = std::sqrt(squared);
            const float attenuation = source.DistanceGain(distance);
            inRange = attenuation > 0;
            const float pan = std::clamp(side / std::max(1e-6f, distance), -1.f, 1.f);
            blocked = inRange && occlusion && obstacle && Intersects(listener, voice.position, center, half);
            if (blocked && playingClip) ++stats.blocked;
            gain *= attenuation * (blocked ? .3f : 1.f);
            target = {gain * std::sqrt(1 - pan), gain * std::sqrt(1 + pan)};
        }
        const bool effects = source.bus == AudioBus::Sfx;
        if (!inRange) {
            // Advance playback while muted. No smoothing, filter or old echo may leak past the boundary.
            voice.gain = voice.filter = voice.low = {};
            voice.delay.reset();
            if (!playingClip) return false;
        } else if (effects && echo && !voice.delay) {
            voice.delay = std::make_unique<EchoLine>();
        }
        for (auto& frame : bus) {
            Frame sample{};
            if (playingClip && !voice.done) {
                auto& clip = *voice.clip;
                if (voice.index == clip.samples.size()) {
                    if (source.streaming) {
                        if (clip.loading || clip.staged.empty()) {
                            ++stats.underruns;
                            break;
                        }
                        clip.samples.swap(clip.staged);
                        clip.staged.clear();
                    }
                    voice.index = 0;
                }
                sample = clip.samples[voice.index++];
                ++voice.played;
                if (!source.loop && voice.played == clip.total) voice.done = true;
            }
            if (!inRange) continue;
            const float mono = (sample[0] + sample[1]) * .5f;
            if (voice.delay) voice.delay->wet += (1.f - voice.delay->wet) * .002f;
            for (size_t c = 0; c < 2; ++c) {
                const float delta = target[c] - voice.gain[c];
                voice.gain[c] = std::abs(delta) < .00001f ? target[c] : voice.gain[c] + delta * .008f;
                const float input = source.spatial ? mono : sample[c];
                voice.filter[c] += (input - voice.filter[c]) * (blocked ? .09f : 1.f);
                float filtered = voice.filter[c];
                if (effects) {
                    voice.low[c] += (filtered - voice.low[c]) * .12f;
                    if (lowPass) filtered = voice.low[c];
                }
                if (voice.delay) {
                    auto& tail = voice.delay->samples[voice.delay->index][c];
                    const float dry = filtered;
                    filtered += tail * voice.delay->wet;
                    tail = dry * .35f + tail * .28f;
                }
                frame[c] += filtered * voice.gain[c];
            }
            if (voice.delay) voice.delay->index = (voice.delay->index + 1) % voice.delay->samples.size();
        }
        if (voice.delay) {
            if (playingClip) voice.delay->remaining = voice.delay->samples.size() * 8;
            else voice.delay->remaining -= std::min(voice.delay->remaining, AudioOutput::Frames);
            if (!voice.delay->remaining) voice.delay.reset();
        }
        return playingClip && gain > 0;
    }

    AudioOutput::Block Mix() {
        ZoneScopedN("Audio.Mix");
        std::array<Frame, AudioOutput::Frames> background{}, effects{};
        stats.blocked = 0;
        bool important = false;
        for (auto& v : voices) {
            const bool sfxBus = v.source.bus == AudioBus::Sfx;
            const bool audible = MixVoice(v, sfxBus ? effects : background);
            important |= audible && sfxBus && v.source.priority >= 2;
        }
        for (auto& tail : tails) MixVoice(tail, effects);
        AudioOutput::Block block{};
        stats.peak = 0;
        const float duckTarget = duck && important ? .32f : 1.f;
        for (size_t i = 0; i < AudioOutput::Frames; ++i) {
            const float delta = duckTarget - stats.duckGain;
            stats.duckGain = std::abs(delta) < .00001f ? duckTarget :
                stats.duckGain + delta * (delta < 0 ? .002f : .00009f);
            for (size_t c = 0; c < 2; ++c) {
                const float value = background[i][c] * stats.duckGain + effects[i][c];
                const float limited = std::clamp(value, -1.f, 1.f);
                stats.peak = std::max(stats.peak, std::abs(limited));
                block[2 * i + c] = static_cast<int16_t>(limited * 32767);
            }
        }
        return block;
    }
};

AudioEngine::AudioEngine(JobSystem& jobs) : m(std::make_unique<Impl>(jobs)) {}
AudioEngine::~AudioEngine() { Shutdown(); }

bool AudioEngine::Initialize(std::unique_ptr<AudioOutput> output) {
    Shutdown();
    m->output = std::move(output);
    m->error = m->output ? "" : "Audio output unavailable";
    return Ready();
}

void AudioEngine::Shutdown() {
    m->output.reset();
    StopAll();
    for (const auto& clip : m->clips) {
        try { m->jobs.Wait(clip->job); } catch (...) {}
    }
    m->clips.clear();
    m->Collect();
}

AudioEngine::Voice AudioEngine::Play(Entity owner, const AudioSource& source, AudioPoint position) {
    if (!Ready()) {
        m->error = "Audio output unavailable";
        return 0;
    }
    if (!owner || source.path.empty() || source.path.find('\0') != std::string::npos ||
        !Finite(position) || !source.ValidRadius() || !(source.gain >= 0 && source.gain <= 1) ||
        source.priority < 0 || source.priority > 3 ||
        (source.bus != AudioBus::Ambience && source.bus != AudioBus::Sfx)) {
        m->error = "Invalid audio source";
        return 0;
    }
    m->Collect();
    const Voice id = m->next++;
    VoiceState request{id, owner, source, position};
    auto admission = m->TryStart(request);
    if (admission == Impl::Admission::Waiting && m->waiting.size() >= VoiceLimit) {
        const auto victim = LowestPriority(m->waiting);
        ++m->stats.rejected;
        if (victim->source.priority >= source.priority) {
            m->error = "Audio loading queue full";
            admission = Impl::Admission::Rejected;
        } else {
            m->waiting.erase(victim);
        }
    }
    if (admission == Impl::Admission::Waiting) m->waiting.push_back(std::move(request));
    if (admission == Impl::Admission::Rejected) request.clip.reset();
    m->Collect();
    return admission == Impl::Admission::Rejected ? 0 : id;
}

void AudioEngine::Stop(Voice voice) {
    m->ForEachVoice([voice](auto& v) { if (v.id == voice) v.Stop(); });
    m->Collect();
}

void AudioEngine::StopOwner(Entity owner) {
    m->ForEachVoice([owner](auto& v) { if (v.owner == owner) v.Stop(); });
    m->Collect();
}

void AudioEngine::StopAll() {
    m->voices.clear();
    m->waiting.clear();
    m->tails.clear();
    m->submitted = false;
    m->stats = {};
    m->error.clear();
    m->listener = {};
    m->right = {1, 0, 0};
    m->obstacle = false;
    m->Collect();
    if (m->output) {
        try { m->output->Reset(); }
        catch (const std::exception& e) { m->error = e.what(); m->output.reset(); }
    }
}

void AudioEngine::Move(Entity owner, AudioPoint position) {
    if (!Finite(position)) { m->error = "Invalid source position"; return; }
    m->ForEachVoice([owner, position](auto& v) { if (v.owner == owner) v.position = position; });
}

void AudioEngine::SetListener(AudioPoint position, AudioPoint right) {
    const float length = std::hypot(right[0], right[1], right[2]);
    if (!Finite(position) || !Finite(right) || length < 1e-6f) {
        m->error = "Invalid listener transform";
        return;
    }
    m->listener = position;
    for (size_t i = 0; i < 3; ++i) m->right[i] = right[i] / length;
}

void AudioEngine::SetObstacle(AudioPoint center, AudioPoint half) {
    if (!Finite(center) || !Finite(half) || *std::min_element(half.begin(), half.end()) <= 0) {
        m->error = "Invalid obstacle";
        return;
    }
    m->obstacle = true;
    m->center = center;
    m->half = half;
}

void AudioEngine::ClearObstacle() { m->obstacle = false; }

void AudioEngine::SetVolume(AudioBus bus, float volume) {
    if (!(volume >= 0 && volume <= 1) || (bus != AudioBus::Ambience && bus != AudioBus::Sfx)) {
        m->error = "Invalid bus volume";
        return;
    }
    (bus == AudioBus::Ambience ? m->ambience : m->sfx) = volume;
}

float AudioEngine::Volume(AudioBus bus) const { return bus == AudioBus::Ambience ? m->ambience : m->sfx; }

void AudioEngine::SetEffects(bool lowPass, bool echo, bool ducking, bool occlusion) {
    m->lowPass = lowPass;
    if (!echo && m->echo) {
        for (auto& voice : m->voices) voice.delay.reset();
        m->tails.clear();
    }
    m->echo = echo;
    m->duck = ducking;
    m->occlusion = occlusion;
}

void AudioEngine::Update() {
    ZoneScopedN("Audio.Update");
    m->Pump();
    if (!m->output || (m->voices.empty() && m->tails.empty())) {
        m->submitted = false;
        return;
    }
    try {
        const size_t queued = m->output->Queued();
        if (!queued && m->submitted) ++m->stats.outputStarvations;
        if (queued > AudioOutput::QueueDepth) throw std::runtime_error("Invalid output queue depth");
        const auto start = std::chrono::steady_clock::now();
        for (size_t i = queued; i < AudioOutput::QueueDepth; ++i) m->output->Submit(m->Mix());
        m->submitted = true;
        if (queued < AudioOutput::QueueDepth)
            m->stats.mixMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() /
                (AudioOutput::QueueDepth - queued);
        m->Collect();
        TracyPlot("Audio.Voices", static_cast<int64_t>(m->stats.voices));
        TracyPlot("Audio.MixMs", m->stats.mixMs);
    } catch (const std::exception& e) {
        m->output.reset();
        StopAll();
        m->error = e.what();
    }
}

bool AudioEngine::Ready() const { return bool(m->output); }
const std::string& AudioEngine::Error() const { return m->error; }
const AudioStats& AudioEngine::Stats() const { return m->stats; }
bool AudioEngine::Playing(Voice id) const {
    const auto matches = [id](const auto& v) { return v.id == id; };
    return std::any_of(m->voices.begin(), m->voices.end(), matches) ||
        std::any_of(m->waiting.begin(), m->waiting.end(), matches);
}
