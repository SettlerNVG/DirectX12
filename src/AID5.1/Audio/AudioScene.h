#pragma once

#include "AudioEngine.h"
#include <vector>

class World;

struct AudioEmitter {
    AudioSource sound;
    enum class Action { Start, Pulse, Gate } action = Action::Start;
};

struct AudioGate {
    bool open = false;
};

// Game-side ownership. Source IDs live only for the current Play session.
class AudioScene {
public:
    explicit AudioScene(JobSystem& jobs) : engine(jobs) {}
    void Update(World& world, Entity camera, bool playing, float movement, bool pulse, bool toggleGate);
    void Stop();
    void Stress(World& world);
    void RemoveBeacon(World& world);
    bool Active() const { return active; }
    bool GateOpen() const { return gateOpen; }
    Entity Beacon() const { return beacon; }
    AudioEngine engine;
private:
    uint64_t generation = 0;
    bool active = false, gateOpen = false;
    Entity beacon = NULL_ENTITY;
    AudioEngine::Voice signal = 0;
    std::vector<Entity> owners;
};
