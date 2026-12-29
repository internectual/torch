#include "audio/audio_system.h"
#include <cassert>
#include <vector>

int main() {
    assert(AudioPcmStreamPolicy::canQueue(0, false));
    assert(AudioPcmStreamPolicy::canQueue(AudioPcmStreamPolicy::MaxQueuedBuffers - 1, false));
    assert(!AudioPcmStreamPolicy::canQueue(AudioPcmStreamPolicy::MaxQueuedBuffers, false));
    assert(!AudioPcmStreamPolicy::canQueue(0, true));

    using AudioSourcePolicy::Candidate;
    std::vector<Candidate> candidates = {
        {1, false, false, 10},
        {1, false, false, 4},
        {0, true, false, 1},
        {0, false, true, 2},
    };
    assert(AudioSourcePolicy::selectSteal(candidates, 2) == 1);
    assert(AudioSourcePolicy::selectSteal(candidates, 1) == -1);
    assert(AudioSourcePolicy::selectSteal(candidates, 0) == -1);

    candidates[1].priority = 0;
    assert(AudioSourcePolicy::selectSteal(candidates, 1) == 1);
    candidates[1].serial = 20;
    candidates[0].priority = 0;
    assert(AudioSourcePolicy::selectSteal(candidates, 1) == 0);

    uint32_t first = 7;
    uint32_t second = 7;
    for (int i = 0; i < 8; ++i)
        assert(AudioSourcePolicy::nextLoopGapMs(first, 10, 20) ==
               AudioSourcePolicy::nextLoopGapMs(second, 10, 20));
    assert(AudioSourcePolicy::nextLoopGapMs(first, 25, 25) == 25);
    assert(AudioSourcePolicy::nextLoopGapMs(first, -5, -1) == 0);

    SoundSource source;
    assert(source.priority == 0 && source.serial == 0);
    assert(source.environmentSend == 0);
    assert(source.offsetSeconds == 0.0f);
    assert(!source.persistent && !source.paused);
    source.loopScheduleConfigured = source.loopScheduleActive = true;
    source.scheduledElapsed = 0.5;
    source.scheduledGap = 0.25;
    source.cancelScheduledLoop();
    assert(!source.loopScheduleActive && source.loopScheduleConfigured);
    assert(source.scheduledElapsed == 0.0 && source.scheduledGap == 0.0);
    assert(SoundSource::clampOffsetSeconds(-1.0f, 1000) == 0.0f);
    assert(SoundSource::clampOffsetSeconds(0.25f, 1000) == 0.25f);
    assert(SoundSource::clampOffsetSeconds(2.0f, 1000) == 1.0f);
    assert(SoundSource::clampOffsetSeconds(2.0f, 0) == 2.0f);

    assert(AudioControlPolicy::clampOutputBoost(3.0f) == 2.0f);
    assert(AudioControlPolicy::clampMicrophoneGain(-1.0f) == 0.0f);
    assert(AudioControlPolicy::clampMicrophoneGate(80.0f) == 50.0f);
    int16_t pcm[] = {1000, -1000};
    AudioCaptureGateState gate;
    AudioControlPolicy::processCapture(pcm, 2, 8000, 2.0f, 0.0f, gate);
    assert(pcm[0] == 2000 && pcm[1] == -2000);
    int16_t silence[] = {0, 0, 0, 0};
    AudioControlPolicy::processCapture(silence, 4, 8000, 1.0f, 5.0f, gate);
    assert(silence[0] == 0 && silence[3] == 0);
    return 0;
}
