#include "AudioEngine.h"
#include <Windows.h>
#include <objbase.h>
#include <xaudio2.h>
#include <wrl/client.h>
#include <atomic>
#include <stdexcept>

namespace {
void Check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) throw std::runtime_error(std::string(operation) + " failed (HRESULT " +
        std::to_string(static_cast<unsigned long>(hr)) + ")");
}

class XAudioOutput final : public AudioOutput, private IXAudio2EngineCallback {
    Microsoft::WRL::ComPtr<IXAudio2> engine;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* voice = nullptr;
    std::array<Block, QueueDepth> buffers{};
    size_t next = 0;
    std::atomic<HRESULT> deviceError{S_OK};
    bool registered = false, comInitialized = false;

    void STDMETHODCALLTYPE OnProcessingPassStart() override {}
    void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnCriticalError(HRESULT hr) override { deviceError.store(hr); }

public:
    void Initialize() {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (com != RPC_E_CHANGED_MODE) {
            Check(com, "Initialize COM");
            comInitialized = true;
        }
        Check(XAudio2Create(engine.GetAddressOf()), "XAudio2 initialization");
        Check(engine->RegisterForCallbacks(this), "XAudio2 callbacks");
        registered = true;
        Check(engine->CreateMasteringVoice(&master), "Audio device");
        Reset();
    }

    ~XAudioOutput() override {
        if (voice) voice->DestroyVoice();
        if (master) master->DestroyVoice();
        if (registered) engine->UnregisterForCallbacks(this);
        engine.Reset();
        if (comInitialized) CoUninitialize();
    }

    void Reset() override {
        Check(deviceError.load(), "Audio device lost");
        // DestroyVoice returns after XAudio2 has finished accessing all queued buffers.
        if (voice) voice->DestroyVoice();
        voice = nullptr;
        next = 0;
        WAVEFORMATEX format{};
        format.wFormatTag = WAVE_FORMAT_PCM;
        format.nChannels = 2;
        format.nSamplesPerSec = Rate;
        format.wBitsPerSample = 16;
        format.nBlockAlign = 4;
        format.nAvgBytesPerSec = Rate * format.nBlockAlign;
        Check(engine->CreateSourceVoice(&voice, &format, XAUDIO2_VOICE_NOPITCH), "Create output voice");
        Check(voice->Start(), "Start output voice");
    }

    size_t Queued() const override {
        Check(deviceError.load(), "Audio device lost");
        XAUDIO2_VOICE_STATE state{};
        voice->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        return state.BuffersQueued;
    }

    void Submit(const Block& block) override {
        // FIFO order and the queue depth guarantee that this slot is no longer in use.
        buffers[next] = block;
        XAUDIO2_BUFFER buffer{};
        buffer.AudioBytes = sizeof(Block);
        buffer.pAudioData = reinterpret_cast<const BYTE*>(buffers[next].data());
        Check(voice->SubmitSourceBuffer(&buffer), "Queue mixed audio");
        next = (next + 1) % QueueDepth;
    }
};
}

std::unique_ptr<AudioOutput> CreateAudioOutput() {
    auto output = std::make_unique<XAudioOutput>();
    output->Initialize();
    return output;
}
