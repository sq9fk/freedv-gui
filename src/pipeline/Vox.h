//=========================================================================
// Name:            Vox.h
// Purpose:         Experimental voice operated PTT (VOX): a level detector
//                  for the microphone audio, a pre-trigger buffer, and
//                  timestamps for measuring how long keying takes.
//
// License:
//
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions
// are met:
//
// - Redistributions of source code must retain the above copyright
// notice, this list of conditions and the following disclaimer.
//
// - Redistributions in binary form must reproduce the above copyright
// notice, this list of conditions and the following disclaimer in the
// documentation and/or other materials provided with the distribution.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
// OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
// EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
// PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
// LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
// NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
// SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
//
//=========================================================================

#ifndef AUDIO_PIPELINE__VOX_H
#define AUDIO_PIPELINE__VOX_H

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "freedv_sanitizers.h"

// Decides from the microphone's level whether the operator is talking.
//
// The audio is measured in fixed windows of WINDOW_MS, so that the result
// doesn't depend on how many samples the sound card hands over at a time.
// A window is "loud" when its RMS level is at or above the threshold. Once
// enough loud windows in a row have been seen (the attack time), the
// detector triggers. While triggered, a window only has to be within
// HYSTERESIS_DB of the threshold to count as speech; once none has for the
// hang time, the detector releases. Speech during the hang time simply
// restarts it.
//
// While inhibited (see VoxEngine's anti-VOX), loud windows don't trigger it:
// it only counts how often they would have.
//
// Single-threaded: the audio thread calls process(), and anything else must
// only look at the detector through VoxEngine's atomics.
class VoxDetector
{
public:
    enum class Event
    {
        None,
        Triggered,
        Released,
    };

    static constexpr int WINDOW_MS = 5;
    static constexpr float HYSTERESIS_DB = 3.0f;
    static constexpr float SILENCE_DBFS = -120.0f;

    explicit VoxDetector(int sampleRate = 48000);

    // Not real-time safe only in the sense that it resets the state.
    void setSampleRate(int sampleRate);
    void configure(float thresholdDbfs, int hangMs, int attackMs);

    // Measures the given samples. Returns the last change of state they
    // caused, if any (the hang time is always longer than a window, so one
    // call can't both trigger and release unless it's given more audio
    // than the hang time).
    Event process(const short* samples, size_t numSamples) FREEDV_NONBLOCKING;

    void reset();

    // While inhibited, the detector doesn't trigger, and loud windows from
    // then don't count towards a trigger once it isn't any more.
    void setInhibited(bool inhibited) { inhibited_ = inhibited; }

    // How often it would have triggered while inhibited (once per run of
    // loud windows long enough to), since the last call.
    int takeHeldBackTriggers()
    {
        int count = heldBackTriggers_;
        heldBackTriggers_ = 0;
        return count;
    }

    bool active() const { return active_; }

    // Level of the last complete window, in dBFS.
    float levelDbfs() const { return levelDbfs_; }

    // Samples measured since the last reset().
    int64_t samplesProcessed() const { return samplesProcessed_; }

    // Where (in samples since the last reset()) the speech that caused the
    // last trigger started: the first window of the attack run.
    int64_t triggerOnsetSample() const { return triggerOnsetSample_; }

    // Where (in samples since the last reset()) the last release happened.
    int64_t releaseSample() const { return releaseSample_; }

    // Where (in samples since the last reset()) the speech before the last
    // release ended: the end of the last window that counted as speech.
    int64_t releaseSpeechEndSample() const { return releaseSpeechEndSample_; }

    // What the microphone did while the detector wasn't triggered, since
    // the last takeIdleStats(): for telling why speech didn't trigger it
    // (too quiet, or too short for the attack time).
    struct IdleStats
    {
        float peakDbfs = SILENCE_DBFS; // loudest window
        int loudWindows = 0;           // windows at or above the threshold
        int longestLoudRun = 0;        // most of them in a row
    };
    IdleStats takeIdleStats();

    int windowSamples() const { return windowSamples_; }
    int hangSamples() const { return hangSamples_; }
    int attackWindows() const { return attackWindows_; }
    float thresholdDbfs() const { return thresholdDbfs_; }

private:
    int sampleRate_;
    int windowSamples_;

    float thresholdDbfs_;
    int hangMs_;
    int attackMs_;
    int hangSamples_;
    int attackWindows_;

    bool active_;
    bool inhibited_;
    int heldBackRun_;
    int heldBackTriggers_;
    double windowSumSquares_;
    int windowFill_;
    int loudWindowsInARow_;
    int64_t candidateOnsetSample_;
    int64_t samplesSinceSpeech_;
    float levelDbfs_;

    int64_t samplesProcessed_;
    int64_t triggerOnsetSample_;
    int64_t releaseSample_;
    int64_t releaseSpeechEndSample_;
    IdleStats idleStats_;

    void recalculate_();
    Event endWindow_() FREEDV_NONBLOCKING;
};

// What the rest of FreeDV shares with the VOX detector, which runs on the
// microphone's audio thread (MainFrame::OnTxInAudioData_()).
//
// Besides deciding when to key, it keeps the last RING_SECONDS of microphone
// audio. While VOX is enabled and FreeDV isn't transmitting, the microphone
// audio doesn't go to the TX pipeline at all (it would only fill infifo2
// with audio that's thrown away at the start of the next TX). When TX
// starts, the TX thread opens the "TX input gate", and the audio thread
// first hands the TX pipeline the audio from shortly before the trigger
// (the pre-trigger time) up to now, then carries on as usual. So the first
// syllable, which a conventional VOX loses while the radio switches over,
// goes out, at the cost of TX audio being delayed by that much. As the TX
// pipeline already waits for 200 ms of audio before it starts, that usually
// costs nothing.
//
// Threads:
//  - audio thread (mic): processMic(), takeTxInput(), all *_ members
//    without an atomic type;
//  - TX thread: setTxInputGate();
//  - TX output audio thread: noteTxOutput();
//  - speaker audio thread: noteRxOutput();
//  - UI thread: prepare(), configuration, armPreTrigger(), and reading the
//    status and timestamps.
class VoxEngine
{
public:
    static constexpr int RING_SECONDS = 2;
    static constexpr int MAX_PRE_TRIGGER_MS = 500;

    // The most audio from before TX started that's handed to the TX
    // pipeline when it does: it all goes out, but delayed by that much for
    // the rest of the over.
    static constexpr int MAX_PRE_ROLL_MS = 1000;

    // Anti-VOX: the microphone picks up the speaker, so while FreeDV plays
    // received audio at least this loud, and for ANTI_VOX_HOLD_MS after,
    // VOX doesn't key. Keying then would only cut off the other station's
    // over. The hold covers the speaker's and the microphone's latency and
    // the room's echo.
    static constexpr float ANTI_VOX_RX_DBFS = -45.0f;
    static constexpr int ANTI_VOX_HOLD_MS = 400;

    // When VOX releases, the end of the speech is followed by the hang
    // time's silence, and when the over carries a backlog (e.g. it started
    // with a re-trigger's pre-roll) much of that is still queued as
    // microphone audio waiting to be encoded. Without the tail cut, all of
    // it is encoded before the EOO. With it, only the guard time after the
    // end of the speech is (the hang time can hold the quiet end of a word
    // that's under the threshold), and the EOO follows straight after.
    // (Modem audio already encoded isn't touched: it's at most about a
    // modem frame.) Only for overs VOX ends; the PTT button and the voice
    // keyer end overs as before.
    static constexpr int DEFAULT_TAIL_GUARD_MS = 150;

    VoxEngine();

    // UI thread, while the audio isn't running: sizes the buffer for the
    // microphone's sample rate. Allocates.
    void prepare(int sampleRate);

    // UI thread. Safe while audio is running.
    void setEnabled(bool enabled);
    void configure(float thresholdDbfs, int hangMs, int preTriggerMs, int attackMs = 10);
    bool enabled() const { return enabled_.load(std::memory_order_acquire); }

    // Audio thread: measures a block of microphone audio and keeps it.
    void processMic(const short* samples, size_t numSamples) FREEDV_NONBLOCKING;

    // Audio thread: the microphone audio that should go to the TX pipeline
    // for the block just given to processMic(). Calls write(ptr, count) up
    // to three times (pre-trigger audio may wrap around the ring buffer).
    // Returns false if VOX isn't in charge of the TX input, in which case
    // the caller should write the block itself as usual.
    template<typename WriteFn>
    bool takeTxInput(const short* block, size_t numSamples, WriteFn&& write) FREEDV_NONBLOCKING;

    // TX thread: the TX pipeline takes (true) or doesn't take (false)
    // microphone audio.
    void setTxInputGate(bool open) FREEDV_NONBLOCKING;

    // TX thread: TX just started, with infifo2 emptied. Counted, so that
    // the audio thread can't miss a new TX however short the RX between.
    void txInputStarted() FREEDV_NONBLOCKING;

    // TX output audio thread: modem audio went to the radio's sound card.
    void noteTxOutput() FREEDV_NONBLOCKING;

    // Speaker audio thread: received audio going to the speaker (anti-VOX).
    void noteRxOutput(const short* samples, size_t numSamples) FREEDV_NONBLOCKING;

    // UI thread: the next TX is one VOX started, so the TX pipeline gets
    // the audio from the pre-trigger time before the trigger.
    void armPreTrigger(bool armed) { preTriggerArmed_.store(armed, std::memory_order_release); }

    // Tail cut (see DEFAULT_TAIL_GUARD_MS).
    //
    // UI thread: how much audio after the end of the speech still goes out
    // (0 or less turns the tail cut off).
    void setTailGuardMs(int ms) { tailGuardMs_.store(ms, std::memory_order_relaxed); }
    int tailGuardMs() const { return tailGuardMs_.load(std::memory_order_relaxed); }

    // UI thread: the over that's about to end is ending because VOX
    // released, so its tail may be cut.
    void armTailCut() { tailCutArmed_.store(true, std::memory_order_release); }

    // Audio thread (mic): some microphone audio didn't fit in the TX
    // pipeline's FIFO, so its contents no longer line up with the ring.
    void noteTxInputLost() FREEDV_NONBLOCKING { txInputLost_.store(true, std::memory_order_release); }

    struct TailCut
    {
        bool apply = false;
        // Of the microphone audio queued for the TX pipeline: how much more
        // to encode, and how much is past the cut (dropped).
        int64_t encodeInputSamples = 0;
        int64_t dropInputSamples = 0;
        // From the end of the speech to the newest audio queued.
        int64_t speechEndToQueueEndSamples = 0;
    };

    // TX thread, once when TX is ending: whether to cut this over's tail,
    // given how much microphone audio is queued for it (at inputSampleRate,
    // which has to be the microphone's for the cut to apply).
    TailCut takeTailCut(int queuedInputSamples, int inputSampleRate) FREEDV_NONBLOCKING;

    // Status, for the UI thread.
    bool active() const { return active_.load(std::memory_order_acquire); }
    float levelDbfs() const { return levelDbfs_.load(std::memory_order_relaxed); }
    uint32_t triggerCount() const { return triggerCount_.load(std::memory_order_acquire); }
    uint32_t releaseCount() const { return releaseCount_.load(std::memory_order_acquire); }

    // steady_clock timestamps in ns (0 = hasn't happened).
    int64_t lastTriggerNs() const { return lastTriggerNs_.load(std::memory_order_acquire); }
    int64_t lastOnsetNs() const { return lastOnsetNs_.load(std::memory_order_acquire); }
    int64_t lastReleaseNs() const { return lastReleaseNs_.load(std::memory_order_acquire); }
    int64_t lastGateOpenNs() const { return lastGateOpenNs_.load(std::memory_order_acquire); }
    int64_t firstTxOutputNs() const { return firstTxOutputNs_.load(std::memory_order_acquire); }
    int lastPreRollMs() const { return lastPreRollMs_.load(std::memory_order_acquire); }
    float lastTriggerLevelDbfs() const { return lastTriggerLevelDbfs_.load(std::memory_order_acquire); }

    // Anti-VOX: triggers held back because FreeDV was playing received
    // audio, and when it last played some loud enough for that (0 = never).
    uint32_t heldBackTriggerCount() const { return heldBackTriggers_.load(std::memory_order_acquire); }
    int64_t lastAudibleRxOutputNs() const { return lastAudibleRxOutputNs_.load(std::memory_order_acquire); }

    // UI thread: the loudest block of received audio that went to the
    // speaker since the last call, in dBFS.
    float takeRxOutputPeakDbfs();

    // UI thread: the microphone's VoxDetector::IdleStats since the last
    // call (diagnostics for speech that didn't trigger VOX).
    VoxDetector::IdleStats takeIdleStats();

    // Loud windows in a row needed to trigger.
    int attackWindows() const;

    static int64_t nowNanoseconds() FREEDV_NONBLOCKING;

private:
    std::atomic<bool> enabled_;
    std::atomic<float> thresholdDbfs_;
    std::atomic<int> hangMs_;
    std::atomic<int> attackMs_;
    std::atomic<int> preTriggerMs_;
    std::atomic<uint32_t> configGeneration_;

    std::atomic<bool> preTriggerArmed_;
    std::atomic<bool> txInputGateRequested_;
    std::atomic<uint32_t> txInputStarts_;
    std::atomic<bool> awaitingFirstTxOutput_;

    std::atomic<bool> active_;
    std::atomic<float> levelDbfs_;
    std::atomic<uint32_t> triggerCount_;
    std::atomic<uint32_t> releaseCount_;
    std::atomic<int64_t> lastTriggerNs_;
    std::atomic<int64_t> lastOnsetNs_;
    std::atomic<int64_t> lastReleaseNs_;
    std::atomic<int64_t> lastGateOpenNs_;
    std::atomic<int64_t> firstTxOutputNs_;
    std::atomic<int> lastPreRollMs_;
    std::atomic<float> lastTriggerLevelDbfs_;
    std::atomic<float> idlePeakDbfs_;
    std::atomic<int> idleLoudWindows_;
    std::atomic<int> idleLongestLoudRun_;
    std::atomic<uint32_t> heldBackTriggers_;
    std::atomic<int64_t> lastAudibleRxOutputNs_;
    std::atomic<float> rxOutputPeakDbfs_;

    // Tail cut.
    std::atomic<int> tailGuardMs_;
    std::atomic<bool> tailCutArmed_;
    std::atomic<int64_t> tailCutRingPos_;     // end of the speech + guard, at the last release (-1: none)
    std::atomic<int64_t> tailSpeechEndRingPos_;
    std::atomic<int64_t> txInputEndRingPos_;  // end of what went to the TX pipeline (-1: nothing yet)
    std::atomic<bool> txInputLost_;
    std::atomic<int> ringSampleRate_;

    // Audio thread only.
    int sampleRate_;
    VoxDetector detector_;
    uint32_t appliedConfigGeneration_;
    std::unique_ptr<short[]> ring_;
    int64_t ringCapacity_;
    int64_t ringWritten_; // total samples ever written to ring_
    bool txInputGateOpen_;
    uint32_t seenTxInputStarts_;
    bool wasEnabled_;
    int64_t triggerOnsetRingPos_; // in ringWritten_ terms
};

template<typename WriteFn>
bool VoxEngine::takeTxInput(const short* block, size_t numSamples, WriteFn&& write) FREEDV_NONBLOCKING
{
    if (!wasEnabled_ || ring_ == nullptr)
    {
        return false;
    }

    auto starts = txInputStarts_.load(std::memory_order_acquire);
    if (starts != seenTxInputStarts_)
    {
        // A new TX, even if this thread never saw the gate closed.
        seenTxInputStarts_ = starts;
        txInputGateOpen_ = false;
    }

    bool gateRequested = txInputGateRequested_.load(std::memory_order_acquire);
    if (!gateRequested)
    {
        // Not transmitting: the microphone audio only goes to the ring.
        txInputGateOpen_ = false;
        return true;
    }

    if (!txInputGateOpen_)
    {
        // TX just started. Hand over what was said since shortly before the
        // trigger, if VOX started this TX, and then this block.
        txInputGateOpen_ = true;

        // processMic() has already put this block in the ring.
        int64_t blockStart = ringWritten_ - (int64_t)numSamples;
        int64_t start = blockStart;
        if (preTriggerArmed_.exchange(false, std::memory_order_acq_rel) && triggerOnsetRingPos_ >= 0)
        {
            int64_t preTriggerSamples = (int64_t)preTriggerMs_.load(std::memory_order_acquire) * sampleRate_ / 1000;
            start = triggerOnsetRingPos_ - preTriggerSamples;

            // Never more than the ring still holds (less a block's worth of
            // margin), nor further back than the ring has been filled.
            int64_t oldest = std::max<int64_t>(0, ringWritten_ - ringCapacity_ + (int64_t)numSamples);
            oldest = std::max(oldest, blockStart - (int64_t)MAX_PRE_ROLL_MS * sampleRate_ / 1000);
            start = std::max(start, oldest);
            start = std::min(start, blockStart);
        }

        lastPreRollMs_.store((int)((blockStart - start) * 1000 / sampleRate_), std::memory_order_release);
        lastGateOpenNs_.store(nowNanoseconds(), std::memory_order_release);
        awaitingFirstTxOutput_.store(true, std::memory_order_release);

        // Everything from start up to the end of this block, straight out of
        // the ring (wrapping around at most once).
        int64_t remaining = ringWritten_ - start;
        int64_t pos = start;
        while (remaining > 0)
        {
            int64_t index = pos % ringCapacity_;
            int64_t chunk = std::min(remaining, ringCapacity_ - index);
            write((const short*)ring_.get() + index, (size_t)chunk);
            pos += chunk;
            remaining -= chunk;
        }
        txInputLost_.store(false, std::memory_order_release);
        txInputEndRingPos_.store(ringWritten_, std::memory_order_release);
        return true;
    }

    write(block, numSamples);
    txInputEndRingPos_.store(ringWritten_, std::memory_order_release);
    return true;
}

// The one instance, shared by the audio threads, the TX thread and the UI.
extern VoxEngine g_voxEngine;

#endif // AUDIO_PIPELINE__VOX_H
