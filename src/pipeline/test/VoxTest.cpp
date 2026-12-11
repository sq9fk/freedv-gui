#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <initializer_list>
#include <cstdlib>
#include <vector>

#include "../Vox.h"
#include "../../test/UnitTestCommon.h"

namespace {

constexpr int SAMPLE_RATE = 48000;
constexpr int WINDOW = SAMPLE_RATE * VoxDetector::WINDOW_MS / 1000;

int msToSamples(int ms) { return SAMPLE_RATE * ms / 1000; }

// A square wave of the given level in dBFS. Its RMS level is its amplitude,
// so a window of it measures exactly that.
std::vector<short> tone(float dbfs, int ms)
{
    short amplitude = (short)std::lround(32768.0 * std::pow(10.0, dbfs / 20.0));
    std::vector<short> result(msToSamples(ms));
    for (size_t index = 0; index < result.size(); index++)
    {
        result[index] = (index % 2) ? amplitude : (short)-amplitude;
    }
    return result;
}

std::vector<short> silence(int ms)
{
    return std::vector<short>(msToSamples(ms), 0);
}

struct Run
{
    int triggers = 0;
    int releases = 0;
};

// Feeds the audio to the detector in blocks of the given size.
Run feed(VoxDetector& detector, std::vector<short> const& audio, size_t blockSize = 480)
{
    Run run;
    for (size_t pos = 0; pos < audio.size(); pos += blockSize)
    {
        size_t count = std::min(blockSize, audio.size() - pos);
        auto event = detector.process(audio.data() + pos, count);
        if (event == VoxDetector::Event::Triggered) run.triggers++;
        if (event == VoxDetector::Event::Released) run.releases++;
    }
    return run;
}

VoxDetector makeDetector(float threshold = -30.0f, int hangMs = 500, int attackMs = 10)
{
    VoxDetector detector(SAMPLE_RATE);
    detector.configure(threshold, hangMs, attackMs);
    return detector;
}

bool silenceNeverTriggers()
{
    auto detector = makeDetector();
    auto run = feed(detector, silence(2000));
    return run.triggers == 0 && !detector.active() && detector.levelDbfs() == VoxDetector::SILENCE_DBFS;
}

bool belowThresholdDoesNotTrigger()
{
    auto detector = makeDetector(-30.0f);
    auto run = feed(detector, tone(-36.0f, 2000));
    return run.triggers == 0 && !detector.active() && std::fabs(detector.levelDbfs() - -36.0f) < 0.1f;
}

bool aboveThresholdTriggers()
{
    auto detector = makeDetector(-30.0f);
    auto run = feed(detector, tone(-20.0f, 100));
    return run.triggers == 1 && detector.active();
}

bool triggersAfterAttackTime()
{
    // 10 ms of attack is two 5 ms windows: a single loud window isn't
    // enough, two in a row are.
    auto detector = makeDetector(-30.0f, 500, 10);
    auto audio = tone(-20.0f, 5);
    auto quiet = silence(20);
    audio.insert(audio.end(), quiet.begin(), quiet.end());
    auto run = feed(detector, audio, 1);
    if (run.triggers != 0 || detector.active())
    {
        std::cout << "[one window triggered] ";
        return false;
    }

    auto loud = tone(-20.0f, 10);
    run = feed(detector, loud, 1);
    if (run.triggers != 1)
    {
        std::cout << "[two windows didn't trigger] ";
        return false;
    }

    // Triggered at the end of the second window; the speech started at the
    // first.
    int64_t onset = msToSamples(25);
    return detector.triggerOnsetSample() == onset && detector.samplesProcessed() == onset + 2 * WINDOW;
}

bool releasesAfterHangTime()
{
    constexpr int HANG_MS = 500;
    auto detector = makeDetector(-30.0f, HANG_MS);
    feed(detector, tone(-20.0f, 200));

    // Not before the hang time...
    auto run = feed(detector, silence(HANG_MS - VoxDetector::WINDOW_MS), 1);
    if (run.releases != 0 || !detector.active())
    {
        std::cout << "[released early] ";
        return false;
    }

    // ...but at it.
    run = feed(detector, silence(VoxDetector::WINDOW_MS), 1);
    return run.releases == 1 && !detector.active() &&
        detector.releaseSample() == msToSamples(200 + HANG_MS);
}

bool speechDuringHangRestartsIt()
{
    // The operator pauses for less than the hang time: no release, and no
    // second trigger either, as TX never stopped.
    constexpr int HANG_MS = 500;
    auto detector = makeDetector(-30.0f, HANG_MS);
    feed(detector, tone(-20.0f, 200));
    auto run = feed(detector, silence(400));
    run.releases += feed(detector, tone(-20.0f, 100)).releases;
    run.triggers += feed(detector, tone(-20.0f, 1)).triggers;
    if (run.releases != 0 || run.triggers != 0 || !detector.active())
    {
        std::cout << "[pause within the hang time was not bridged] ";
        return false;
    }

    // The hang time starts again from the end of the new speech.
    run = feed(detector, silence(HANG_MS - 10), 1);
    if (run.releases != 0)
    {
        std::cout << "[hang time not restarted] ";
        return false;
    }
    run = feed(detector, silence(20), 1);
    return run.releases == 1;
}

bool retriggersAfterRelease()
{
    // Speech, a pause longer than the hang time, more speech: two overs.
    auto detector = makeDetector(-30.0f, 300);
    auto first = feed(detector, tone(-20.0f, 200));
    auto pause = feed(detector, silence(400));
    auto second = feed(detector, tone(-20.0f, 200));
    return first.triggers == 1 && pause.releases == 1 && second.triggers == 1 && detector.active() &&
        detector.triggerOnsetSample() == msToSamples(600);
}

bool hysteresisHoldsQuieterSpeech()
{
    // Once triggered, speech a little under the threshold (within
    // HYSTERESIS_DB) still counts; well under it doesn't.
    auto detector = makeDetector(-30.0f, 300);
    feed(detector, tone(-20.0f, 100));
    auto run = feed(detector, tone(-30.0f - VoxDetector::HYSTERESIS_DB + 1.0f, 1000));
    if (run.releases != 0 || !detector.active())
    {
        std::cout << "[speech within the hysteresis released] ";
        return false;
    }

    run = feed(detector, tone(-30.0f - VoxDetector::HYSTERESIS_DB - 3.0f, 1000));
    return run.releases == 1 && !detector.active();
}

bool inhibitedDetectorHoldsBackTriggers()
{
    auto detector = makeDetector(-30.0f);
    detector.setInhibited(true);
    auto first = feed(detector, tone(-20.0f, 200));
    int heldBackFirst = detector.takeHeldBackTriggers();
    feed(detector, silence(20));
    auto second = feed(detector, tone(-20.0f, 100));
    int heldBackSecond = detector.takeHeldBackTriggers();
    return first.triggers == 0 && second.triggers == 0 && !detector.active() &&
        heldBackFirst == 1 && heldBackSecond == 1 && detector.takeHeldBackTriggers() == 0;
}

bool inhibitedBlipsAreNotHeldBackTriggers()
{
    // Too short for the attack time: wouldn't have triggered anyway.
    auto detector = makeDetector(-30.0f, 500, 20);
    detector.setInhibited(true);
    std::vector<short> audio;
    for (int i = 0; i < 5; i++)
    {
        auto blip = tone(-20.0f, VoxDetector::WINDOW_MS);
        auto gap = silence(20);
        audio.insert(audio.end(), blip.begin(), blip.end());
        audio.insert(audio.end(), gap.begin(), gap.end());
    }
    auto run = feed(detector, audio, WINDOW);
    return run.triggers == 0 && detector.takeHeldBackTriggers() == 0;
}

bool triggersOnAFreshRunOnceNoLongerInhibited()
{
    // Speech going on from while inhibited triggers once it isn't, but only
    // after a fresh attack time, and starts where that run did.
    auto detector = makeDetector(-30.0f, 500, 10);
    detector.setInhibited(true);
    feed(detector, tone(-20.0f, 100), WINDOW);
    detector.setInhibited(false);
    auto run = feed(detector, tone(-20.0f, 100), WINDOW);
    return run.triggers == 1 && detector.active() &&
        detector.triggerOnsetSample() == msToSamples(100) && detector.takeHeldBackTriggers() == 1;
}

bool inhibitionDoesNotEndSpeechAlreadyTriggered()
{
    auto detector = makeDetector(-30.0f, 100);
    auto first = feed(detector, tone(-20.0f, 50));
    detector.setInhibited(true);
    auto second = feed(detector, tone(-20.0f, 200));
    return first.triggers == 1 && second.triggers == 0 && second.releases == 0 &&
        detector.active() && detector.takeHeldBackTriggers() == 0;
}

bool resultDoesNotDependOnBlockSize()
{
    std::vector<short> audio = silence(103);
    for (auto part : { tone(-20.0f, 157), silence(250), tone(-25.0f, 300), silence(900), tone(-15.0f, 80), silence(1000) })
    {
        audio.insert(audio.end(), part.begin(), part.end());
    }

    int64_t expectedOnset = -1;
    int64_t expectedRelease = -1;
    int expectedTriggers = -1;
    for (size_t blockSize : std::initializer_list<size_t>{ 1, 37, 441, 480, 1024, 4800, 48000 })
    {
        auto detector = makeDetector(-30.0f, 600);
        auto run = feed(detector, audio, blockSize);
        if (expectedTriggers == -1)
        {
            expectedOnset = detector.triggerOnsetSample();
            expectedRelease = detector.releaseSample();
            expectedTriggers = run.triggers;
        }
        else if (detector.triggerOnsetSample() != expectedOnset || detector.releaseSample() != expectedRelease)
        {
            std::cout << "[block size " << blockSize << " gave a different result] ";
            return false;
        }
    }

    // Two overs: the pause of 250 ms is bridged by the 600 ms hang, the one
    // of 900 ms isn't. (Event counts per block can merge, so positions are
    // what's compared above.)
    return expectedOnset == msToSamples(103 + 157 + 250 + 300 + 900) &&
        expectedRelease == msToSamples(103 + 157 + 250 + 300 + 900 + 80 + 600);
}

//-----------------------------------------------------------------------------
// VoxEngine: what goes to the TX pipeline.
//-----------------------------------------------------------------------------

// Audio whose samples say where they are, loud or quiet, so what comes out
// of the engine can be checked sample by sample.
short numbered(int64_t index, bool loud)
{
    int magnitude = loud ? 8000 + (int)(index % 1000) : 1 + (int)(index % 50);
    return (short)((index % 2) ? magnitude : -magnitude);
}

// What the engine sent to the TX pipeline. Written to like infifo2 is,
// without allocating (takeTxInput() is real-time code).
struct SentAudio
{
    std::vector<short> samples = std::vector<short>(10 * SAMPLE_RATE);
    size_t count = 0;

    size_t size() const { return count; }
    bool empty() const { return count == 0; }
    short operator[](size_t index) const { return samples[index]; }
};

struct EngineHarness
{
    VoxEngine engine;
    int64_t position = 0;
    SentAudio sentToTx;

    explicit EngineHarness(int preTriggerMs = 100, bool enable = true)
    {
        engine.prepare(SAMPLE_RATE);
        engine.configure(-30.0f, 300, preTriggerMs, 10);
        engine.setEnabled(enable);
    }

    // Returns false if the engine left the block to the caller.
    bool block(bool loud, int samples = 480)
    {
        std::vector<short> audio(samples);
        for (auto& sample : audio)
        {
            sample = numbered(position++, loud);
        }
        engine.processMic(audio.data(), audio.size());
        return engine.takeTxInput(audio.data(), audio.size(), [&](const short* data, size_t count) FREEDV_NONBLOCKING {
            size_t room = sentToTx.samples.size() - sentToTx.count;
            count = std::min(count, room);
            std::copy(data, data + count, sentToTx.samples.data() + sentToTx.count);
            sentToTx.count += count;
        });
    }

    bool sentIsNumberedFrom(int64_t start, bool loudFrom, int64_t loudStart)
    {
        for (size_t index = 0; index < sentToTx.size(); index++)
        {
            int64_t sampleIndex = start + (int64_t)index;
            short expected = numbered(sampleIndex, loudFrom && sampleIndex >= loudStart);
            if (sentToTx[index] != expected)
            {
                std::cout << "[sample " << index << " is " << sentToTx[index] << ", expected " << expected << "] ";
                return false;
            }
        }
        return true;
    }
};

bool disabledLeavesTxInputAlone()
{
    EngineHarness harness(100, false);
    harness.engine.setTxInputGate(false);
    return !harness.block(true) && !harness.engine.active() && harness.engine.triggerCount() == 0;
}

bool nothingGoesToTxWhileReceiving()
{
    EngineHarness harness;
    harness.engine.setTxInputGate(false);
    for (int i = 0; i < 100; i++)
    {
        if (!harness.block(i >= 50)) return false;
    }
    return harness.sentToTx.empty() && harness.engine.active() && harness.engine.triggerCount() == 1;
}

bool txStartSendsAudioFromBeforeTheTrigger()
{
    constexpr int PRE_TRIGGER_MS = 100;
    EngineHarness harness(PRE_TRIGGER_MS);
    harness.engine.setTxInputGate(false);

    // A second of quiet, then speech, then the time it takes to key up.
    for (int i = 0; i < 100; i++) harness.block(false);
    int64_t speechStart = harness.position;
    for (int i = 0; i < 2; i++) harness.block(true);
    if (harness.engine.triggerCount() != 1)
    {
        std::cout << "[didn't trigger] ";
        return false;
    }
    for (int i = 0; i < 6; i++) harness.block(true);

    // VOX keys and TX starts.
    harness.engine.armPreTrigger(true);
    harness.engine.txInputStarted();
    harness.block(true);

    // Everything from the pre-trigger time before the speech started.
    int64_t expectedStart = speechStart - msToSamples(PRE_TRIGGER_MS);
    if ((int64_t)harness.sentToTx.size() != harness.position - expectedStart)
    {
        std::cout << "[sent " << harness.sentToTx.size() << " samples, expected " << (harness.position - expectedStart) << "] ";
        return false;
    }
    if (harness.engine.lastPreRollMs() != (int)((harness.position - 480 - expectedStart) * 1000 / SAMPLE_RATE))
    {
        std::cout << "[pre-roll reported as " << harness.engine.lastPreRollMs() << " ms] ";
        return false;
    }

    // After that, block by block, with nothing missing in between.
    for (int i = 0; i < 10; i++) harness.block(true);
    return harness.sentIsNumberedFrom(expectedStart, true, speechStart) &&
        (int64_t)harness.sentToTx.size() == harness.position - expectedStart;
}

bool txStartedOtherwiseSendsOnlyNewAudio()
{
    // PTT button with VOX enabled: nothing from before.
    EngineHarness harness;
    harness.engine.setTxInputGate(false);
    for (int i = 0; i < 20; i++) harness.block(false);
    int64_t txStart = harness.position;
    harness.engine.setTxInputGate(true);
    for (int i = 0; i < 5; i++) harness.block(false);
    return harness.sentIsNumberedFrom(txStart, false, 0) &&
        (int64_t)harness.sentToTx.size() == harness.position - txStart &&
        harness.engine.lastPreRollMs() == 0;
}

bool preRollIsLimited()
{
    // A trigger long before TX starts (e.g. while the previous over was
    // ending) doesn't delay the new over by more than MAX_PRE_ROLL_MS.
    EngineHarness harness(VoxEngine::MAX_PRE_TRIGGER_MS);
    harness.engine.setTxInputGate(false);
    for (int i = 0; i < 10; i++) harness.block(false);
    for (int i = 0; i < 150; i++) harness.block(true); // 1.5 s of speech
    harness.engine.armPreTrigger(true);
    harness.engine.setTxInputGate(true);
    harness.block(true);

    int64_t maxPreRoll = msToSamples(VoxEngine::MAX_PRE_ROLL_MS);
    return (int64_t)harness.sentToTx.size() == maxPreRoll + 480 &&
        harness.engine.lastPreRollMs() == VoxEngine::MAX_PRE_ROLL_MS &&
        harness.sentIsNumberedFrom(harness.position - 480 - maxPreRoll, true, 0);
}

bool gateClosesAgainAfterTx()
{
    EngineHarness harness;
    harness.engine.setTxInputGate(true);
    for (int i = 0; i < 5; i++) harness.block(true);
    auto sentDuringTx = harness.sentToTx.size();
    harness.engine.setTxInputGate(false);
    for (int i = 0; i < 5; i++) harness.block(true);
    return sentDuringTx == 5 * 480 && harness.sentToTx.size() == sentDuringTx;
}

bool newTxIsSeenEvenIfTheGateNeverLookedClosed()
{
    // One TX ends and the next starts before the audio thread runs again
    // (e.g. a re-trigger while the previous over was ending): the second
    // TX still gets its pre-trigger audio.
    EngineHarness harness;
    harness.engine.txInputStarted();
    for (int i = 0; i < 5; i++) harness.block(false);
    for (int i = 0; i < 10; i++) harness.block(true);
    auto sentInFirstTx = harness.sentToTx.size();

    harness.engine.setTxInputGate(false);
    harness.engine.armPreTrigger(true);
    harness.engine.txInputStarted();
    harness.block(true);

    // The trigger came at block 5 (onset at its start); 100 ms before that
    // is block -5, i.e. the start of the ring.
    return sentInFirstTx == 15 * 480 &&
        harness.sentToTx.size() == sentInFirstTx + 16 * 480 &&
        harness.engine.lastPreRollMs() == 150;
}

bool idleStatsShowWhySpeechDidNotTrigger()
{
    auto detector = makeDetector(-30.0f, 500, 10);

    // Too quiet: measured, but nothing at the threshold.
    feed(detector, tone(-36.0f, 200));
    auto quiet = detector.takeIdleStats();

    // Loud, but each time for one window only (5 ms), less than the
    // 10 ms attack time.
    std::vector<short> blips;
    for (int i = 0; i < 3; i++)
    {
        auto loud = tone(-20.0f, VoxDetector::WINDOW_MS);
        auto gap = silence(50);
        blips.insert(blips.end(), loud.begin(), loud.end());
        blips.insert(blips.end(), gap.begin(), gap.end());
    }
    auto run = feed(detector, blips, WINDOW);
    auto blipStats = detector.takeIdleStats();
    auto empty = detector.takeIdleStats();

    return std::fabs(quiet.peakDbfs - -36.0f) < 0.1f && quiet.loudWindows == 0 && quiet.longestLoudRun == 0 &&
        run.triggers == 0 &&
        std::fabs(blipStats.peakDbfs - -20.0f) < 0.1f && blipStats.loudWindows == 3 && blipStats.longestLoudRun == 1 &&
        empty.peakDbfs == VoxDetector::SILENCE_DBFS && empty.loudWindows == 0 && empty.longestLoudRun == 0;
}

bool engineCollectsIdleStatsUntilTaken()
{
    EngineHarness harness;
    for (int i = 0; i < 5; i++) harness.block(false);
    auto stats = harness.engine.takeIdleStats();
    auto again = harness.engine.takeIdleStats();
    return stats.peakDbfs > VoxDetector::SILENCE_DBFS && stats.loudWindows == 0 &&
        again.peakDbfs == VoxDetector::SILENCE_DBFS &&
        harness.engine.attackWindows() == 2;
}

bool speakerAudioHoldsBackVox()
{
    EngineHarness harness;
    harness.engine.setTxInputGate(false);
    auto speaker = tone(-20.0f, 20);
    harness.engine.noteRxOutput(speaker.data(), speaker.size());
    for (int i = 0; i < 20; i++) harness.block(true);
    auto& e = harness.engine;
    return e.triggerCount() == 0 && !e.active() && e.heldBackTriggerCount() == 1 &&
        e.lastAudibleRxOutputNs() != 0 && std::fabs(e.takeRxOutputPeakDbfs() - -20.0f) < 0.1f &&
        e.takeRxOutputPeakDbfs() == VoxDetector::SILENCE_DBFS && harness.sentToTx.empty();
}

bool quietSpeakerAudioDoesNotHoldBackVox()
{
    EngineHarness harness;
    harness.engine.setTxInputGate(false);
    auto speaker = tone(VoxEngine::ANTI_VOX_RX_DBFS - 6.0f, 20);
    harness.engine.noteRxOutput(speaker.data(), speaker.size());
    for (int i = 0; i < 5; i++) harness.block(true);
    auto& e = harness.engine;
    return e.triggerCount() == 1 && e.heldBackTriggerCount() == 0 && e.lastAudibleRxOutputNs() == 0;
}

bool voxKeysAgainOnceTheSpeakerHasBeenQuiet()
{
    EngineHarness harness;
    harness.engine.setTxInputGate(false);
    auto speaker = tone(-20.0f, 20);
    harness.engine.noteRxOutput(speaker.data(), speaker.size());
    for (int i = 0; i < 5; i++) harness.block(true);
    bool heldBack = harness.engine.triggerCount() == 0 && harness.engine.heldBackTriggerCount() == 1;

    std::this_thread::sleep_for(std::chrono::milliseconds(VoxEngine::ANTI_VOX_HOLD_MS + 50));
    for (int i = 0; i < 5; i++) harness.block(true);
    return heldBack && harness.engine.triggerCount() == 1 && harness.engine.active() &&
        harness.engine.heldBackTriggerCount() == 1;
}

bool disabledVoxIgnoresSpeakerAudio()
{
    EngineHarness harness(100, false);
    auto speaker = tone(-20.0f, 20);
    harness.engine.noteRxOutput(speaker.data(), speaker.size());
    return harness.engine.lastAudibleRxOutputNs() == 0 &&
        harness.engine.takeRxOutputPeakDbfs() == VoxDetector::SILENCE_DBFS;
}

bool reportsTimestamps()
{
    EngineHarness harness;
    harness.engine.setTxInputGate(false);
    auto before = VoxEngine::nowNanoseconds();
    for (int i = 0; i < 5; i++) harness.block(true);
    for (int i = 0; i < 40; i++) harness.block(false);
    harness.engine.armPreTrigger(true);
    harness.engine.setTxInputGate(true);
    harness.block(false);
    harness.engine.noteTxOutput();
    auto firstOut = harness.engine.firstTxOutputNs();
    harness.engine.noteTxOutput(); // only the first one counts
    auto after = VoxEngine::nowNanoseconds();

    auto& e = harness.engine;
    return e.triggerCount() == 1 && e.releaseCount() == 1 &&
        e.lastOnsetNs() <= e.lastTriggerNs() &&
        e.lastTriggerNs() >= before && e.lastTriggerNs() <= e.lastReleaseNs() &&
        e.lastReleaseNs() <= e.lastGateOpenNs() && e.lastGateOpenNs() <= firstOut &&
        e.firstTxOutputNs() == firstOut && firstOut <= after;
}

// An over VOX keyed: quiet, speech (triggers), TX starts, more speech, then
// quiet until VOX releases (hang time 300 ms). Returns where the speech
// ended, in samples.
int64_t talkUntilRelease(EngineHarness& harness, int speechBlocks = 50)
{
    harness.engine.setTxInputGate(false);
    for (int i = 0; i < 20; i++) harness.block(false);
    for (int i = 0; i < 10; i++) harness.block(true);
    harness.engine.armPreTrigger(true);
    harness.engine.txInputStarted();
    for (int i = 0; i < speechBlocks; i++) harness.block(true);
    int64_t speechEnd = harness.position;
    while (harness.engine.active()) harness.block(false);
    return speechEnd;
}

bool tailCutKeepsTheGuardAfterTheSpeech()
{
    EngineHarness harness;
    int64_t speechEnd = talkUntilRelease(harness);
    harness.engine.armTailCut();

    // Nothing of this over has been encoded yet: all of it is queued.
    int queued = (int)harness.sentToTx.size();
    auto cut = harness.engine.takeTailCut(queued, SAMPLE_RATE);
    int64_t head = harness.position - queued;
    int64_t expectedEncode = speechEnd + msToSamples(VoxEngine::DEFAULT_TAIL_GUARD_MS) - head;
    if (!cut.apply || cut.encodeInputSamples != expectedEncode ||
        cut.dropInputSamples != queued - expectedEncode ||
        cut.speechEndToQueueEndSamples != harness.position - speechEnd)
    {
        std::cout << "[apply " << cut.apply << ", encode " << cut.encodeInputSamples << " (expected " << expectedEncode
                  << "), drop " << cut.dropInputSamples << "] ";
        return false;
    }

    // What's encoded ends with the guard time of quiet after the speech.
    return harness.sentToTx[(size_t)(speechEnd - head - 1)] == numbered(speechEnd - 1, true) &&
        harness.sentToTx[(size_t)(expectedEncode - 1)] == numbered(head + expectedEncode - 1, false);
}

bool tailCutDropsAllWhenThePastCutIsEncoded()
{
    EngineHarness harness;
    int64_t speechEnd = talkUntilRelease(harness);
    harness.engine.armTailCut();

    // The TX thread has kept up: only the newest 20 ms are queued.
    int queued = msToSamples(20);
    auto cut = harness.engine.takeTailCut(queued, SAMPLE_RATE);
    int64_t head = harness.position - queued;
    int64_t cutPos = speechEnd + msToSamples(VoxEngine::DEFAULT_TAIL_GUARD_MS);
    return head > cutPos && cut.apply && cut.encodeInputSamples == 0 && cut.dropInputSamples == queued;
}

bool tailCutOnlyWhenArmedAndOnce()
{
    EngineHarness harness;
    talkUntilRelease(harness);
    int queued = (int)harness.sentToTx.size();
    if (harness.engine.takeTailCut(queued, SAMPLE_RATE).apply) return false;
    harness.engine.armTailCut();
    if (!harness.engine.takeTailCut(queued, SAMPLE_RATE).apply) return false;
    return !harness.engine.takeTailCut(queued, SAMPLE_RATE).apply;
}

bool tailCutAlsoWhenTalkingAgain()
{
    EngineHarness harness;
    int64_t speechEnd = talkUntilRelease(harness);
    harness.engine.armTailCut();

    // VOX triggers again before the TX thread ends the over.
    for (int i = 0; i < 12; i++) harness.block(true);
    if (!harness.engine.active()) return false;
    int queued = (int)harness.sentToTx.size();
    auto cut = harness.engine.takeTailCut(queued, SAMPLE_RATE);
    int64_t head = harness.position - queued;
    int64_t expectedEncode = speechEnd + msToSamples(VoxEngine::DEFAULT_TAIL_GUARD_MS) - head;
    if (!cut.apply || cut.encodeInputSamples != expectedEncode || cut.dropInputSamples != queued - expectedEncode)
    {
        return false;
    }

    // The next over's pre-roll starts before the new speech, so what the
    // cut dropped of it goes out there.
    int64_t newSpeechStart = harness.position - 12 * 480;
    harness.sentToTx.count = 0;
    harness.engine.setTxInputGate(false);
    harness.block(true);
    harness.engine.armPreTrigger(true);
    harness.engine.txInputStarted();
    harness.block(true);
    int64_t firstSent = harness.position - (int64_t)harness.sentToTx.size();
    return firstSent <= newSpeechStart;
}

bool tailCutOffWithNoGuard()
{
    EngineHarness harness;
    harness.engine.setTailGuardMs(0);
    talkUntilRelease(harness);
    harness.engine.armTailCut();
    return !harness.engine.takeTailCut((int)harness.sentToTx.size(), SAMPLE_RATE).apply;
}

bool tailCutNotWhenTxInputWasLost()
{
    EngineHarness harness;
    talkUntilRelease(harness);
    harness.engine.noteTxInputLost();
    harness.engine.armTailCut();
    return !harness.engine.takeTailCut((int)harness.sentToTx.size(), SAMPLE_RATE).apply;
}

bool tailCutNotAtAnotherSampleRate()
{
    EngineHarness harness;
    talkUntilRelease(harness);
    harness.engine.armTailCut();
    return !harness.engine.takeTailCut((int)harness.sentToTx.size(), SAMPLE_RATE / 2).apply;
}

bool newTxForgetsAnArmedTailCut()
{
    EngineHarness harness;
    talkUntilRelease(harness);
    harness.engine.armTailCut();
    harness.engine.txInputStarted();
    return !harness.engine.takeTailCut((int)harness.sentToTx.size(), SAMPLE_RATE).apply;
}


}

int main()
{
    executeTestCase("silenceNeverTriggers", silenceNeverTriggers);
    executeTestCase("belowThresholdDoesNotTrigger", belowThresholdDoesNotTrigger);
    executeTestCase("aboveThresholdTriggers", aboveThresholdTriggers);
    executeTestCase("triggersAfterAttackTime", triggersAfterAttackTime);
    executeTestCase("releasesAfterHangTime", releasesAfterHangTime);
    executeTestCase("speechDuringHangRestartsIt", speechDuringHangRestartsIt);
    executeTestCase("retriggersAfterRelease", retriggersAfterRelease);
    executeTestCase("hysteresisHoldsQuieterSpeech", hysteresisHoldsQuieterSpeech);
    executeTestCase("inhibitedDetectorHoldsBackTriggers", inhibitedDetectorHoldsBackTriggers);
    executeTestCase("inhibitedBlipsAreNotHeldBackTriggers", inhibitedBlipsAreNotHeldBackTriggers);
    executeTestCase("triggersOnAFreshRunOnceNoLongerInhibited", triggersOnAFreshRunOnceNoLongerInhibited);
    executeTestCase("inhibitionDoesNotEndSpeechAlreadyTriggered", inhibitionDoesNotEndSpeechAlreadyTriggered);
    executeTestCase("resultDoesNotDependOnBlockSize", resultDoesNotDependOnBlockSize);
    executeTestCase("disabledLeavesTxInputAlone", disabledLeavesTxInputAlone);
    executeTestCase("nothingGoesToTxWhileReceiving", nothingGoesToTxWhileReceiving);
    executeTestCase("txStartSendsAudioFromBeforeTheTrigger", txStartSendsAudioFromBeforeTheTrigger);
    executeTestCase("txStartedOtherwiseSendsOnlyNewAudio", txStartedOtherwiseSendsOnlyNewAudio);
    executeTestCase("preRollIsLimited", preRollIsLimited);
    executeTestCase("gateClosesAgainAfterTx", gateClosesAgainAfterTx);
    executeTestCase("newTxIsSeenEvenIfTheGateNeverLookedClosed", newTxIsSeenEvenIfTheGateNeverLookedClosed);
    executeTestCase("idleStatsShowWhySpeechDidNotTrigger", idleStatsShowWhySpeechDidNotTrigger);
    executeTestCase("engineCollectsIdleStatsUntilTaken", engineCollectsIdleStatsUntilTaken);
    executeTestCase("speakerAudioHoldsBackVox", speakerAudioHoldsBackVox);
    executeTestCase("quietSpeakerAudioDoesNotHoldBackVox", quietSpeakerAudioDoesNotHoldBackVox);
    executeTestCase("voxKeysAgainOnceTheSpeakerHasBeenQuiet", voxKeysAgainOnceTheSpeakerHasBeenQuiet);
    executeTestCase("disabledVoxIgnoresSpeakerAudio", disabledVoxIgnoresSpeakerAudio);
    executeTestCase("reportsTimestamps", reportsTimestamps);
    executeTestCase("tailCutKeepsTheGuardAfterTheSpeech", tailCutKeepsTheGuardAfterTheSpeech);
    executeTestCase("tailCutDropsAllWhenThePastCutIsEncoded", tailCutDropsAllWhenThePastCutIsEncoded);
    executeTestCase("tailCutOnlyWhenArmedAndOnce", tailCutOnlyWhenArmedAndOnce);
    executeTestCase("tailCutAlsoWhenTalkingAgain", tailCutAlsoWhenTalkingAgain);
    executeTestCase("tailCutOffWithNoGuard", tailCutOffWithNoGuard);
    executeTestCase("tailCutNotWhenTxInputWasLost", tailCutNotWhenTxInputWasLost);
    executeTestCase("tailCutNotAtAnotherSampleRate", tailCutNotAtAnotherSampleRate);
    executeTestCase("newTxForgetsAnArmedTailCut", newTxForgetsAnArmedTailCut);
    return testResult();
}
