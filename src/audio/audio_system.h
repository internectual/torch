#pragma once
#include "core/math.h"
#include <cstdint>
#include <cmath>
#include <string>
#include <vector>
#include <functional>
#include <unordered_map>
#include <cstddef>
#include <algorithm>
#include <limits>

struct AudioDeviceInfo {
    std::string name;        // Empty selects the backend/system default.
    std::string description; // User-facing label.
};

struct AudioCaptureGateState {
    float envelope = 0.0f;
    float level = 1.0f;
    uint32_t holdSamples = 0;
    bool enabled = false;
};

namespace AudioControlPolicy {
inline float clampMicrophoneGain(float gain) {
    return std::clamp(std::isfinite(gain) ? gain : 1.0f, 0.0f, 8.0f);
}

inline float clampMicrophoneGate(float percent) {
    return std::clamp(std::isfinite(percent) ? percent : 0.0f, 0.0f, 50.0f);
}

inline float clampOutputBoost(float boost) {
    return std::clamp(std::isfinite(boost) ? boost : 1.0f, 0.0f, 2.0f);
}

inline void processCapture(int16_t* samples, size_t count, int sampleRate,
                           float gain, float gatePercent, AudioCaptureGateState& gate) {
    if (!samples || count == 0) return;
    gain = clampMicrophoneGain(gain);
    const float threshold = clampMicrophoneGate(gatePercent) / 100.0f;
    if (threshold <= 0.0f) {
        for (size_t i = 0; i < count; ++i) {
            const float scaled = std::clamp(static_cast<float>(samples[i]) * gain,
                                            -32768.0f, 32767.0f);
            samples[i] = static_cast<int16_t>(scaled);
        }
        gate = {};
        return;
    }

    if (!gate.enabled) {
        gate.envelope = 0.0f;
        gate.level = 0.0f;
        gate.holdSamples = 0;
        gate.enabled = true;
    }

    const float rate = static_cast<float>(std::max(sampleRate, 1));
    const uint32_t holdSamples = static_cast<uint32_t>(rate * 0.25f);
    const float decay = std::clamp(1.0f - 1.0f / (rate * 0.02f), 0.0f, 1.0f);
    const float openStep = 1.0f / (rate * 0.005f);
    const float closeStep = 1.0f / (rate * 0.04f);
    for (size_t i = 0; i < count; ++i) {
        float value = std::clamp(static_cast<float>(samples[i]) * gain,
                                 -32768.0f, 32767.0f) / 32768.0f;
        const float magnitude = std::fabs(value);
        gate.envelope = magnitude > gate.envelope ? magnitude : gate.envelope * decay;
        if (gate.envelope >= threshold) gate.holdSamples = holdSamples;
        else if (gate.holdSamples > 0) --gate.holdSamples;
        const float target = gate.holdSamples > 0 ? 1.0f : 0.0f;
        if (gate.level < target) gate.level = std::min(target, gate.level + openStep);
        else if (gate.level > target) gate.level = std::max(target, gate.level - closeStep);
        value *= gate.level;
        samples[i] = static_cast<int16_t>(std::clamp(value * 32767.0f,
                                                      -32768.0f, 32767.0f));
    }
}
} // namespace AudioControlPolicy

struct AudioConfig {
    bool enabled = true;
    float masterVolume = 1.0f;
    float sfxVolume = 1.0f;
    float musicVolume = 0.5f;
    float outputBoost = 1.0f;
    float microphoneGain = 1.0f;
    float microphoneGate = 0.0f;
    std::string outputDevice;
    std::string inputDevice;
    int32_t maxSources = 32;
};

namespace AudioSourcePolicy {
struct Candidate {
    int priority = 0;
    bool persistent = false;
    bool paused = false;
    uint64_t serial = 0;
};

// Return the oldest lower-priority source that may be reclaimed, or -1 when
// the request must be rejected. This is deliberately GL-free for deterministic
// allocation tests and keeps protected script sources out of the steal pool.
inline int selectSteal(const std::vector<Candidate>& candidates, int priority) {
    int selected = -1;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto& candidate = candidates[i];
        if (candidate.persistent || candidate.paused || candidate.priority >= priority)
            continue;
        if (selected < 0 || candidate.priority < candidates[selected].priority ||
            (candidate.priority == candidates[selected].priority &&
             candidate.serial < candidates[selected].serial))
            selected = static_cast<int>(i);
    }
    return selected;
}

inline uint32_t nextLoopGapMs(uint32_t& state, int32_t minimum, int32_t maximum) {
    const uint32_t lo = static_cast<uint32_t>(std::max(0, minimum));
    const uint32_t hi = static_cast<uint32_t>(std::max(static_cast<int32_t>(lo), maximum));
    state = state * 1664525u + 1013904223u;
    return lo + (hi == lo ? 0u : state % (hi - lo + 1u));
}
}

namespace AudioPcmStreamPolicy {
constexpr size_t MaxQueuedBuffers = 64;
inline bool canQueue(size_t queuedBuffers, bool finished) {
    return !finished && queuedBuffers < MaxQueuedBuffers;
}
} // namespace AudioPcmStreamPolicy

// OpenAL listener state must never receive a non-finite camera sample. Invalid
// network/demo transforms are ignored rather than poisoning spatial audio.
inline Point3F sanitizeListenerVector(const Point3F& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) &&
                   std::isfinite(value.z)
        ? value : Point3F{};
}

struct SoundBuffer {
    uint32_t buffer{};
    bool loaded = false;
    uint32_t durationMs = 0;
    bool load(const uint8_t* data, size_t size);
    bool loadPcm16(const int16_t* samples, size_t count, int sampleRate = 8000);
    bool loadWav(const uint8_t* data, size_t size);
    bool loadOgg(const uint8_t* data, size_t size);
    void destroy();
};

struct SoundSource {
    uint32_t source{};
    bool playing = false;
    bool paused = false;
    float volume = 1.0f;
    float pitch = 1.0f;
    bool looping = false;
    Point3F position{};
    Point3F velocity{};
    bool positional = false;
    bool relative = true;
    bool persistent = false; // Script-created sources remain valid after playback stops.
    int priority = 0;
    uint64_t serial = 0;
    bool underwater = false;
    // 0 is unobstructed and 1 is fully occluded. The gain reduction is kept
    // independent of EFX so occlusion remains safe on fallback OpenAL devices.
    float occlusion = 0.0f;
    float referenceDistance = 1.0f;
    float maxDistance = 100.0f;
    // The distances the description asked for (alxDisableOuterFalloffs
    // restores them on loopers).
    float descReferenceDistance = 1.0f;
    float descMaxDistance = 100.0f;
    float rolloffFactor = 1.0f;
    float offsetSeconds = 0.0f;
    uint32_t auxiliarySend = 0;
    int auxiliarySendIndex = 0;
    uint32_t auxiliaryFilter = 0;
    uint32_t environmentSend = 0;
    std::vector<uint32_t> queuedPcmBuffers;
    bool pcmStream = false;
    bool pcmStreamFinished = false;
    bool pcmStreamDrained = false;
    SoundBuffer* scheduledBuffer = nullptr;
    bool loopScheduleActive = false;
    bool loopScheduleConfigured = false;
    int32_t loopRepeatCount = 0;
    int32_t loopRepeatsRemaining = 0;
    int32_t loopGapMinMs = 0;
    int32_t loopGapMaxMs = 0;
    uint32_t loopRandomState = 1;
    uint32_t loopInitialRandomState = 1;
    double scheduledElapsed = 0.0;
    double scheduledGap = 0.0;

    static constexpr float clampRolloff(float factor) {
        return factor < 0.0f ? 0.0f : factor;
    }
    static constexpr float clampPitch(float value) {
        return value < 0.01f ? 0.01f : value;
    }

    void play(SoundBuffer* buffer);
    // Stop the scheduler as well as the backend source. A later explicit
    // play can restart the configured schedule.
    void cancelScheduledLoop() {
        loopScheduleActive = false;
        scheduledElapsed = 0.0;
        scheduledGap = 0.0;
    }
    void stop();
    void pause();
    void resume();
    void setVolume(float vol);
    void setUnderwater(bool underwater, uint32_t filter = 0);
    void setOcclusion(float amount);
    void setPitch(float p);
    void setPosition(const Point3F& pos);
    void setVelocity(const Point3F& velocity);
    void setRelative(bool relative);
    void setAuxiliarySend(uint32_t slot, int sendIndex = 0, uint32_t filter = 0);
    void setEnvironmentSend(uint32_t slot, bool enabled);
    void setDistance(float reference, float maxDistance);
    void setRolloff(float factor);
    void setOffsetSeconds(float seconds);
    static constexpr float clampOffsetSeconds(float seconds, uint32_t durationMs) {
        if (!std::isfinite(seconds) || seconds < 0.0f) return 0.0f;
        const float duration = static_cast<float>(durationMs) / 1000.0f;
        return duration > 0.0f ? std::min(seconds, duration) : seconds;
    }
    void setLooping(bool loop);
    void setLoopSchedule(int32_t loopCount, int32_t minGapMs, int32_t maxGapMs,
                         uint32_t deterministicSeed = 1);
    void advance(float seconds);
    bool isPlaying() const;
    void destroy();
};

struct AudioEnvironmentState {
    bool enabled = false;
    std::unordered_map<std::string, int> ints;
    std::unordered_map<std::string, float> floats;

    static constexpr float clamp(float value) {
        return value < -100000.0f ? -100000.0f :
               value > 100000.0f ? 100000.0f : value;
    }
    bool setInt(const std::string& name, int value) {
        if (name.empty()) return false;
        ints[name] = value;
        return true;
    }
    bool setFloat(const std::string& name, float value) {
        if (name.empty() || !std::isfinite(value)) return false;
        floats[name] = clamp(value);
        return true;
    }
    void clear() { enabled = false; ints.clear(); floats.clear(); }
};

class AudioSystem {
public:
    AudioSystem();
    ~AudioSystem();

    bool init();
    void shutdown();

    void update(const Point3F& listenerPos, const Point3F& listenerVel,
                const Point3F& listenerForward, const Point3F& listenerUp,
                bool underwater = false);
    void setListenerPosition(const Point3F& position);
    void setListenerVelocity(const Point3F& velocity);
    void setListenerOrientation(const Point3F& forward, const Point3F& up);
    void setUnderwater(bool underwater);
    void setListenerGain(float gain);
    // The OpenAL listener's current position and velocity (zero when audio
    // is not running), and the driver description getAudioDriverInfo gives:
    // vendor, version, renderer, extensions and the device, tab separated.
    Point3F listenerPosition() const;
    Point3F listenerVelocity() const;
    std::string driverInfo() const;
    float listenerGain() const { return listenerGain_; }
    bool setOutputDevice(const std::string& device);
    bool setInputDevice(const std::string& device);
    bool outputLimiterSupported() const;
    static std::vector<AudioDeviceInfo> outputDevices();
    static std::vector<AudioDeviceInfo> inputDevices();
    void setOutputBoost(float boost);
    void setMicrophoneGain(float gain);
    void setMicrophoneGate(float percent);
    std::string activeOutputDevice() const;
    std::string activeInputDevice() const;
    bool isUnderwater() const { return underwater_; }
    void setEnvironmental(bool enabled);
    void clearEnvironmentState();
    bool environmentalEnabled() const { return environment_.enabled; }
    bool environmentalSupported() const;
    bool setEnvironmenti(const std::string& name, int value);
    bool setEnvironmentf(const std::string& name, float value);
    int environmenti(const std::string& name) const;
    float environmentf(const std::string& name) const;

    // These values are deliberately simple: V12 provides no authored reverb
    // data for this path, so underwater sound uses filtering and attenuation.
    static constexpr float underwaterSourceGain() { return 0.72f; }
    static constexpr float underwaterListenerGain() { return 0.65f; }
    static constexpr float underwaterHighFrequencyGain() { return 0.18f; }
    static constexpr uint32_t selectWetEffect(bool underwater, uint32_t dry, uint32_t wet) {
        return underwater && wet ? wet : dry;
    }
    static constexpr float occlusionGain(float amount) {
        return 1.0f - (amount < 0.0f ? 0.0f : amount > 1.0f ? 1.0f : amount) * 0.75f;
    }
    static constexpr float clampEnvironmentValue(float value) { return AudioEnvironmentState::clamp(value); }

    SoundBuffer* loadSound(const char* path);
    SoundSource* playPcm16(const int16_t* samples, size_t count, int sampleRate = 8000,
                           float volume = 1.0f);
    SoundSource* createPcmStream(float volume = 1.0f, int priority = 3);
    bool queuePcm16(SoundSource* stream, const int16_t* samples, size_t count,
                    int sampleRate = 8000);
    void finishPcmStream(SoundSource* stream);
    bool pcmStreamDrained(SoundSource* stream);
    void releasePcmStream(SoundSource* stream);
    SoundSource* createSource(bool persistent = false, int priority = 0);
    // audio.cc alxDisableOuterFalloffs / alxSetInnerFalloffScale: forced
    // outer falloffs (FORCED_OUTER_FALLOFF) and scaled inner ones for 3D
    // sources, for hardware providers.
    void disableOuterFalloffs(bool disable);
    void setInnerFalloffScale(float scale);
    static bool outerFalloffsDisabled();
    static float innerFalloffScale();
    // audio.cc's channel volumes by Audio::AudioTypes, clamped 0..1; the
    // effect channel is the sound-effect volume, the music one the stream's.
    enum AudioType { DefaultAudioType, ChatAudioType, GuiAudioType, EffectAudioType, VoiceAudioType,
                     MusicAudioType, NumAudioTypes };
    bool setChannelVolume(int type, float volume);
    float channelVolume(int type) const;
    // alxPlayMusicStream / alxStopMusicStream: one streamed MP3 track; its end
    // (or a stop) reaches onMusicFinished(stopped) from advance(), as
    // alxStreamUpdate calls finishedMusicStream.
    bool playMusic(const std::string& path);
    void stopMusic();
    std::function<void(bool stopped)> onMusicFinished;
    void updateStreams();
    bool initCapture(int sampleRate = 8000, int bufferSamples = 1024);
    void destroyCapture();
    bool startCapture();
    void stopCapture();
    size_t captureSamples(int16_t* samples, size_t count);
    bool isCapturing() const;
    void setCaptureGainScale(float scale);
    float captureGainScale() const;
    void releaseSource(SoundSource* source);
    bool isSourceAlive(const SoundSource* source) const;
    bool isBufferAlive(const SoundBuffer* buffer) const;

    AudioConfig& config() { return cfg; }
    bool isInitialized() const { return initialized; }

    void stopAll();
    void pauseAll();
    void resumeAll();
    void setPlaybackRate(float rate);
    void advance(float seconds);
    float playbackRate() const { return playbackRate_; }

private:
    struct Impl;
    Impl* impl;
    AudioConfig cfg;
    bool initialized = false;
    float playbackRate_ = 1.0f;
    bool underwater_ = false;
    float listenerGain_ = 1.0f;
    AudioEnvironmentState environment_;

    void applyEnvironment();
    void applyListenerGain();
    void updatePcmStream(SoundSource* stream);
};
