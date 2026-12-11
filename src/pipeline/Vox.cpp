//=========================================================================
// Name:            Vox.cpp
// Purpose:         Experimental voice operated PTT (VOX).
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

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "Vox.h"

VoxEngine g_voxEngine;

//-----------------------------------------------------------------------------
// VoxDetector
//-----------------------------------------------------------------------------

VoxDetector::VoxDetector(int sampleRate)
    : sampleRate_(sampleRate)
    , windowSamples_(1)
    , thresholdDbfs_(-40.0f)
    , hangMs_(800)
    , attackMs_(10)
    , hangSamples_(1)
    , attackWindows_(1)
{
    recalculate_();
    reset();
}

void VoxDetector::setSampleRate(int sampleRate)
{
    sampleRate_ = std::max(sampleRate, 1000);
    recalculate_();
    reset();
}

void VoxDetector::configure(float thresholdDbfs, int hangMs, int attackMs)
{
    thresholdDbfs_ = std::clamp(thresholdDbfs, SILENCE_DBFS, 0.0f);
    hangMs_ = std::max(hangMs, 0);
    attackMs_ = std::max(attackMs, 0);
    recalculate_();
}

void VoxDetector::recalculate_()
{
    windowSamples_ = std::max(1, sampleRate_ * WINDOW_MS / 1000);

    // At least one window of hang, so that a release can only follow the
    // window after the last one with speech in it.
    hangSamples_ = std::max(windowSamples_, (int)((int64_t)hangMs_ * sampleRate_ / 1000));

    attackWindows_ = std::max(1, (attackMs_ + WINDOW_MS - 1) / WINDOW_MS);
}

void VoxDetector::reset()
{
    active_ = false;
    inhibited_ = false;
    heldBackRun_ = 0;
    heldBackTriggers_ = 0;
    windowSumSquares_ = 0;
    windowFill_ = 0;
    loudWindowsInARow_ = 0;
    candidateOnsetSample_ = 0;
    samplesSinceSpeech_ = 0;
    levelDbfs_ = SILENCE_DBFS;
    samplesProcessed_ = 0;
    triggerOnsetSample_ = -1;
    releaseSample_ = -1;
    releaseSpeechEndSample_ = -1;
    idleStats_ = IdleStats();
}

VoxDetector::IdleStats VoxDetector::takeIdleStats()
{
    auto stats = idleStats_;
    idleStats_ = IdleStats();
    return stats;
}

VoxDetector::Event VoxDetector::process(const short* samples, size_t numSamples) FREEDV_NONBLOCKING
{
    Event lastEvent = Event::None;
    for (size_t index = 0; index < numSamples; index++)
    {
        double sample = samples[index];
        windowSumSquares_ += sample * sample;
        windowFill_++;
        samplesProcessed_++;

        if (windowFill_ >= windowSamples_)
        {
            auto event = endWindow_();
            if (event != Event::None)
            {
                lastEvent = event;
            }
        }
    }
    return lastEvent;
}

VoxDetector::Event VoxDetector::endWindow_() FREEDV_NONBLOCKING
{
    double meanSquare = windowSumSquares_ / windowFill_;
    double rms = std::sqrt(meanSquare) / 32768.0;
    levelDbfs_ = (rms > 0) ? std::max((float)(20.0 * std::log10(rms)), SILENCE_DBFS) : SILENCE_DBFS;

    int64_t windowStart = samplesProcessed_ - windowFill_;
    windowSumSquares_ = 0;
    windowFill_ = 0;

    if (!active_)
    {
        idleStats_.peakDbfs = std::max(idleStats_.peakDbfs, levelDbfs_);
        if (levelDbfs_ >= thresholdDbfs_ && inhibited_)
        {
            // Loud enough, but not allowed to trigger: count it once per
            // run that would have, and build no run to trigger on later.
            heldBackRun_++;
            if (heldBackRun_ == attackWindows_)
            {
                heldBackTriggers_++;
            }
            loudWindowsInARow_ = 0;
            idleStats_.loudWindows++;
            idleStats_.longestLoudRun = std::max(idleStats_.longestLoudRun, heldBackRun_);
        }
        else if (levelDbfs_ >= thresholdDbfs_)
        {
            heldBackRun_ = 0;
            if (loudWindowsInARow_ == 0)
            {
                candidateOnsetSample_ = windowStart;
            }
            loudWindowsInARow_++;
            idleStats_.loudWindows++;
            idleStats_.longestLoudRun = std::max(idleStats_.longestLoudRun, loudWindowsInARow_);

            if (loudWindowsInARow_ >= attackWindows_)
            {
                active_ = true;
                triggerOnsetSample_ = candidateOnsetSample_;
                samplesSinceSpeech_ = 0;
                loudWindowsInARow_ = 0;
                return Event::Triggered;
            }
        }
        else
        {
            loudWindowsInARow_ = 0;
            heldBackRun_ = 0;
        }
    }
    else
    {
        if (levelDbfs_ >= thresholdDbfs_ - HYSTERESIS_DB)
        {
            // Still talking (or talking again during the hang time).
            samplesSinceSpeech_ = 0;
        }
        else
        {
            samplesSinceSpeech_ += windowSamples_;
            if (samplesSinceSpeech_ >= hangSamples_)
            {
                active_ = false;
                releaseSample_ = samplesProcessed_;
                releaseSpeechEndSample_ = samplesProcessed_ - samplesSinceSpeech_;
                loudWindowsInARow_ = 0;
                return Event::Released;
            }
        }
    }

    return Event::None;
}

//-----------------------------------------------------------------------------
// VoxEngine
//-----------------------------------------------------------------------------

VoxEngine::VoxEngine()
    : enabled_(false)
    , thresholdDbfs_(-40.0f)
    , hangMs_(800)
    , attackMs_(10)
    , preTriggerMs_(100)
    , configGeneration_(1)
    , preTriggerArmed_(false)
    , txInputGateRequested_(true)
    , txInputStarts_(0)
    , awaitingFirstTxOutput_(false)
    , active_(false)
    , levelDbfs_(VoxDetector::SILENCE_DBFS)
    , triggerCount_(0)
    , releaseCount_(0)
    , lastTriggerNs_(0)
    , lastOnsetNs_(0)
    , lastReleaseNs_(0)
    , lastGateOpenNs_(0)
    , firstTxOutputNs_(0)
    , lastPreRollMs_(0)
    , lastTriggerLevelDbfs_(VoxDetector::SILENCE_DBFS)
    , idlePeakDbfs_(VoxDetector::SILENCE_DBFS)
    , idleLoudWindows_(0)
    , idleLongestLoudRun_(0)
    , heldBackTriggers_(0)
    , lastAudibleRxOutputNs_(0)
    , rxOutputPeakDbfs_(VoxDetector::SILENCE_DBFS)
    , tailGuardMs_(DEFAULT_TAIL_GUARD_MS)
    , tailCutArmed_(false)
    , tailCutRingPos_(-1)
    , tailSpeechEndRingPos_(-1)
    , txInputEndRingPos_(-1)
    , txInputLost_(false)
    , ringSampleRate_(0)
    , sampleRate_(48000)
    , detector_(48000)
    , appliedConfigGeneration_(0)
    , ringCapacity_(0)
    , ringWritten_(0)
    , txInputGateOpen_(true)
    , seenTxInputStarts_(0)
    , wasEnabled_(false)
    , triggerOnsetRingPos_(-1)
{
}

void VoxEngine::prepare(int sampleRate)
{
    sampleRate_ = std::max(sampleRate, 1000);
    detector_.setSampleRate(sampleRate_);
    appliedConfigGeneration_ = 0;

    ringCapacity_ = (int64_t)sampleRate_ * RING_SECONDS;
    ring_ = std::make_unique<short[]>(ringCapacity_);
    memset(ring_.get(), 0, ringCapacity_ * sizeof(short));
    ringWritten_ = 0;
    triggerOnsetRingPos_ = -1;
    txInputGateOpen_ = false;
    seenTxInputStarts_ = txInputStarts_.load(std::memory_order_acquire);
    wasEnabled_ = false;
    ringSampleRate_.store(sampleRate_, std::memory_order_release);
    tailCutRingPos_.store(-1, std::memory_order_release);
    tailSpeechEndRingPos_.store(-1, std::memory_order_release);
    txInputEndRingPos_.store(-1, std::memory_order_release);

    active_.store(false, std::memory_order_release);
    levelDbfs_.store(VoxDetector::SILENCE_DBFS, std::memory_order_relaxed);
    preTriggerArmed_.store(false, std::memory_order_release);
}

void VoxEngine::setEnabled(bool enabled)
{
    enabled_.store(enabled, std::memory_order_release);
}

void VoxEngine::configure(float thresholdDbfs, int hangMs, int preTriggerMs, int attackMs)
{
    thresholdDbfs_.store(thresholdDbfs, std::memory_order_relaxed);
    hangMs_.store(hangMs, std::memory_order_relaxed);
    attackMs_.store(attackMs, std::memory_order_relaxed);
    preTriggerMs_.store(std::clamp(preTriggerMs, 0, MAX_PRE_TRIGGER_MS), std::memory_order_relaxed);
    configGeneration_.fetch_add(1, std::memory_order_release);
}

int64_t VoxEngine::nowNanoseconds() FREEDV_NONBLOCKING
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void VoxEngine::processMic(const short* samples, size_t numSamples) FREEDV_NONBLOCKING
{
    if (!enabled_.load(std::memory_order_acquire) || ring_ == nullptr)
    {
        if (wasEnabled_)
        {
            wasEnabled_ = false;
            detector_.reset();
            active_.store(false, std::memory_order_release);
            levelDbfs_.store(VoxDetector::SILENCE_DBFS, std::memory_order_relaxed);
        }
        return;
    }

    if (!wasEnabled_)
    {
        // Just enabled: start afresh. If TX is in progress, the next block
        // goes to it via takeTxInput() as if TX had just started.
        wasEnabled_ = true;
        detector_.reset();
        ringWritten_ = 0;
        triggerOnsetRingPos_ = -1;
        txInputGateOpen_ = false;
        tailCutRingPos_.store(-1, std::memory_order_release);
        tailSpeechEndRingPos_.store(-1, std::memory_order_release);
        txInputEndRingPos_.store(-1, std::memory_order_release);
    }

    auto generation = configGeneration_.load(std::memory_order_acquire);
    if (generation != appliedConfigGeneration_)
    {
        appliedConfigGeneration_ = generation;
        detector_.configure(
            thresholdDbfs_.load(std::memory_order_relaxed),
            hangMs_.load(std::memory_order_relaxed),
            attackMs_.load(std::memory_order_relaxed));
    }

    // Keep the audio, for the pre-trigger.
    size_t toCopy = std::min((int64_t)numSamples, ringCapacity_);
    const short* src = samples + (numSamples - toCopy);
    int64_t pos = ringWritten_ + (int64_t)(numSamples - toCopy);
    size_t copied = 0;
    while (copied < toCopy)
    {
        int64_t index = pos % ringCapacity_;
        size_t chunk = std::min((size_t)(ringCapacity_ - index), toCopy - copied);
        memcpy(ring_.get() + index, src + copied, chunk * sizeof(short));
        copied += chunk;
        pos += chunk;
    }
    ringWritten_ += numSamples;

    // Anti-VOX: no triggering while the speaker plays received audio.
    int64_t audibleRxNs = lastAudibleRxOutputNs_.load(std::memory_order_acquire);
    detector_.setInhibited(
        audibleRxNs != 0 && nowNanoseconds() - audibleRxNs < (int64_t)ANTI_VOX_HOLD_MS * 1000000LL);

    auto event = detector_.process(samples, numSamples);
    levelDbfs_.store(detector_.levelDbfs(), std::memory_order_relaxed);

    int heldBack = detector_.takeHeldBackTriggers();
    if (heldBack > 0)
    {
        heldBackTriggers_.fetch_add((uint32_t)heldBack, std::memory_order_acq_rel);
    }

    // Merge this block's idle statistics into what the UI thread hasn't
    // taken yet.
    auto idle = detector_.takeIdleStats();
    float peak = idlePeakDbfs_.load(std::memory_order_relaxed);
    while (idle.peakDbfs > peak &&
        !idlePeakDbfs_.compare_exchange_weak(peak, idle.peakDbfs, std::memory_order_relaxed))
    {
    }
    if (idle.loudWindows > 0)
    {
        idleLoudWindows_.fetch_add(idle.loudWindows, std::memory_order_relaxed);
    }
    int run = idleLongestLoudRun_.load(std::memory_order_relaxed);
    while (idle.longestLoudRun > run &&
        !idleLongestLoudRun_.compare_exchange_weak(run, idle.longestLoudRun, std::memory_order_relaxed))
    {
    }

    if (event == VoxDetector::Event::Triggered)
    {
        auto now = nowNanoseconds();

        // The detector and the ring count the same samples since the
        // detector was last reset.
        triggerOnsetRingPos_ = detector_.triggerOnsetSample();
        int64_t onsetAgoNs = (ringWritten_ - triggerOnsetRingPos_) * 1000000000LL / sampleRate_;

        lastTriggerLevelDbfs_.store(detector_.levelDbfs(), std::memory_order_relaxed);
        lastOnsetNs_.store(now - onsetAgoNs, std::memory_order_relaxed);
        lastTriggerNs_.store(now, std::memory_order_relaxed);
        active_.store(true, std::memory_order_release);
        triggerCount_.fetch_add(1, std::memory_order_acq_rel);
    }
    else if (event == VoxDetector::Event::Released)
    {
        // Where the tail cut would end this over (ring and detector count
        // the same samples).
        int64_t speechEnd = detector_.releaseSpeechEndSample();
        int64_t guard = (int64_t)std::max(tailGuardMs_.load(std::memory_order_relaxed), 0) * sampleRate_ / 1000;
        tailSpeechEndRingPos_.store(speechEnd, std::memory_order_relaxed);
        tailCutRingPos_.store(speechEnd + guard, std::memory_order_release);

        lastReleaseNs_.store(nowNanoseconds(), std::memory_order_relaxed);
        active_.store(false, std::memory_order_release);
        releaseCount_.fetch_add(1, std::memory_order_acq_rel);
    }
}

VoxDetector::IdleStats VoxEngine::takeIdleStats()
{
    VoxDetector::IdleStats stats;
    stats.peakDbfs = idlePeakDbfs_.exchange(VoxDetector::SILENCE_DBFS, std::memory_order_relaxed);
    stats.loudWindows = idleLoudWindows_.exchange(0, std::memory_order_relaxed);
    stats.longestLoudRun = idleLongestLoudRun_.exchange(0, std::memory_order_relaxed);
    return stats;
}

float VoxEngine::takeRxOutputPeakDbfs()
{
    return rxOutputPeakDbfs_.exchange(VoxDetector::SILENCE_DBFS, std::memory_order_relaxed);
}

void VoxEngine::noteRxOutput(const short* samples, size_t numSamples) FREEDV_NONBLOCKING
{
    if (numSamples == 0 || !enabled_.load(std::memory_order_acquire))
    {
        return;
    }

    double sumSquares = 0;
    for (size_t index = 0; index < numSamples; index++)
    {
        double sample = samples[index];
        sumSquares += sample * sample;
    }
    double rms = std::sqrt(sumSquares / numSamples) / 32768.0;
    float levelDbfs = (rms > 0) ?
        std::max((float)(20.0 * std::log10(rms)), VoxDetector::SILENCE_DBFS) : VoxDetector::SILENCE_DBFS;

    float peak = rxOutputPeakDbfs_.load(std::memory_order_relaxed);
    while (levelDbfs > peak &&
        !rxOutputPeakDbfs_.compare_exchange_weak(peak, levelDbfs, std::memory_order_relaxed))
    {
    }

    if (levelDbfs >= ANTI_VOX_RX_DBFS)
    {
        lastAudibleRxOutputNs_.store(nowNanoseconds(), std::memory_order_release);
    }
}

int VoxEngine::attackWindows() const
{
    int attackMs = attackMs_.load(std::memory_order_relaxed);
    return std::max(1, (attackMs + VoxDetector::WINDOW_MS - 1) / VoxDetector::WINDOW_MS);
}

void VoxEngine::setTxInputGate(bool open) FREEDV_NONBLOCKING
{
    txInputGateRequested_.store(open, std::memory_order_release);
}

void VoxEngine::txInputStarted() FREEDV_NONBLOCKING
{
    tailCutArmed_.store(false, std::memory_order_release);
    txInputStarts_.fetch_add(1, std::memory_order_acq_rel);
    txInputGateRequested_.store(true, std::memory_order_release);
}

VoxEngine::TailCut VoxEngine::takeTailCut(int queuedInputSamples, int inputSampleRate) FREEDV_NONBLOCKING
{
    TailCut cut;
    if (!tailCutArmed_.exchange(false, std::memory_order_acq_rel))
    {
        return cut;
    }

    // Also when VOX has triggered again meanwhile: this over ends anyway,
    // and the new speech is in the next over's pre-roll, which starts from
    // the ring at the new trigger. Cutting here keys that over sooner, so
    // the pre-roll still reaches back to the start of the speech. Not if
    // the queue doesn't line up with the ring.
    int64_t cutPos = tailCutRingPos_.load(std::memory_order_acquire);
    int64_t speechEnd = tailSpeechEndRingPos_.load(std::memory_order_relaxed);
    int64_t end = txInputEndRingPos_.load(std::memory_order_acquire);
    if (!enabled_.load(std::memory_order_acquire) ||
        tailGuardMs_.load(std::memory_order_relaxed) <= 0 ||
        inputSampleRate != ringSampleRate_.load(std::memory_order_acquire) ||
        txInputLost_.load(std::memory_order_acquire) ||
        cutPos < 0 || end < 0 || queuedInputSamples < 0)
    {
        return cut;
    }

    // The oldest queued sample's place in the ring.
    int64_t head = end - queuedInputSamples;

    cut.apply = true;
    cut.speechEndToQueueEndSamples = end - speechEnd;
    if (cutPos >= head)
    {
        cut.encodeInputSamples = std::min<int64_t>(queuedInputSamples, cutPos - head);
        cut.dropInputSamples = queuedInputSamples - cut.encodeInputSamples;
    }
    else
    {
        // Encoded already, up to the newest frame or so.
        cut.dropInputSamples = queuedInputSamples;
    }
    return cut;
}

void VoxEngine::noteTxOutput() FREEDV_NONBLOCKING
{
    if (awaitingFirstTxOutput_.load(std::memory_order_acquire) &&
        awaitingFirstTxOutput_.exchange(false, std::memory_order_acq_rel))
    {
        firstTxOutputNs_.store(nowNanoseconds(), std::memory_order_release);
    }
}
