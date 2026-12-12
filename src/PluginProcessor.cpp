#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "params/ParameterIds.h"
#include "params/ParameterLayout.h"

#include <BinaryData.h>

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace
{
    // The small, Silentium-specific config surface PresetManager needs (see
    // src/presets/PresetManager.h's class docs) - everything else about the
    // preset system is fully generic and portable across the suite (see
    // basilica-audio/nave's docs/preset-system-notes.md, the M2 pilot's
    // replication recipe).
    basilica::presets::PresetManagerConfig makePresetManagerConfig()
    {
        // JucePlugin_CFBundleIdentifier expands to a raw (unquoted) token
        // sequence, not a string literal - JUCE_STRINGIFY() is the
        // documented way to turn it into one. This is always
        // "com.yvesvogl.silentium" here (BUNDLE_ID in CMakeLists.txt),
        // matching the "plugin" field baked into every
        // presets/factory/*.json file.
        basilica::presets::PresetManagerConfig config;
        config.pluginId = JUCE_STRINGIFY (JucePlugin_CFBundleIdentifier);
        config.pluginName = JucePlugin_Name;
        config.manufacturerName = "Basilica Audio";
        // Presets saved before the suite adopted its trading name still live
        // under the old folder. PresetManager copies them across on first
        // construction - copies, never moves, so an older build still finds
        // its own. See docs/branding.md.
        config.legacyManufacturerName = "Yves Vogl";
        config.pluginVersion = JucePlugin_VersionString;
        // userPresetsDirectoryOverrideForTests intentionally left
        // default-constructed (empty) - production instances always use the
        // real platform-standard preset location (see PresetManager.h).
        return config;
    }

    // BinaryData symbol names are derived from the presets/factory/*.json
    // file names passed to juce_add_binary_data() in CMakeLists.txt (dots
    // become underscores) - this list must stay in sync with that SOURCES
    // list. Order here only affects factory-preset iteration order before
    // getAllPresets() re-sorts alphabetically, so it isn't otherwise
    // significant.
    std::vector<basilica::presets::FactoryPresetAsset> makeFactoryPresetAssets()
    {
        return {
            { BinaryData::default_json, BinaryData::default_jsonSize },
            { BinaryData::surgicalMute_json, BinaryData::surgicalMute_jsonSize },
            { BinaryData::naturalDecay_json, BinaryData::naturalDecay_jsonSize },
            { BinaryData::pickAttackFocus_json, BinaryData::pickAttackFocus_jsonSize },
            { BinaryData::diKeyedWorkflow_json, BinaryData::diKeyedWorkflow_jsonSize },
            { BinaryData::ambientSustain_json, BinaryData::ambientSustain_jsonSize },
            { BinaryData::chugLock_json, BinaryData::chugLock_jsonSize },
            { BinaryData::duckUnderLead_json, BinaryData::duckUnderLead_jsonSize },
            { BinaryData::listenCheck_json, BinaryData::listenCheck_jsonSize },
            { BinaryData::expanderGlue_json, BinaryData::expanderGlue_jsonSize },
        };
    }

    std::atomic<int> liveLatencyPollerCount { 0 };
    std::atomic<int> liveApvtsCount { 0 };

    // Shared between the destroying thread and the message-thread task that
    // deletes the APVTS (see ApvtsDeleter::operator()). All fields are guarded
    // by `mutex`.
    struct ApvtsHandoff
    {
        enum class State { pending, running, done, cancelled };

        std::mutex mutex;
        std::condition_variable condition;
        State state = State::pending;
    };

    juce::AudioProcessorValueTreeState* makeApvts (juce::AudioProcessor& processor)
    {
        auto* state = new juce::AudioProcessorValueTreeState (processor, nullptr, "PARAMETERS",
                                                              SilentiumAudioProcessor::createParameterLayout());
        ++liveApvtsCount;
        return state;
    }

    void deleteApvts (juce::AudioProcessorValueTreeState* state) noexcept
    {
        delete state;
        --liveApvtsCount;
    }
}

//==============================================================================
// Owns the 25 ms juce::Timer that publishes live Lookahead latency (SILENTIUM-06).
//
// Why this is not a Timer base of the processor (JUCE 8.0.18 sources):
//  - juce_Timer.cpp TimerThread::callTimers() releases the timer-queue lock
//    before invoking timer->timerCallback(), so Timer::stopTimer() on another
//    thread cannot wait for, or cancel, a callback the message thread has
//    already picked up (juce_Timer.h documents exactly this for stopTimer()).
//  - juce_Timer.cpp ~Timer() asserts that a running timer is only destroyed
//    on a thread holding the message-manager lock, and stopTimer() writes the
//    plain int timerPeriodMs that the message thread reads.
//  - JuceAU::~JuceAU (juce_audio_plugin_client_AU_1.mm) simply does
//    `juceFilter = nullptr` - no MessageManagerLock, host-chosen thread.
//
// Lifetime contract:
//  - the Timer is only ever stopped and destroyed on the message thread (or
//    a thread holding the MessageManagerLock, or when no MessageManager
//    exists, in which case no callback can run). A callback therefore can
//    never overlap the Timer's own destruction.
//  - the callback touches the processor only while holding ownerMutex and
//    only if owner is non-null. retire() clears owner under that mutex, so
//    after retire() returns no callback can reach the processor, and
//    retire() blocks only for the length of one callback body (a mutex plus
//    two int accesses and, rarely, setLatencySamples()) - never on the
//    message thread, so it cannot deadlock against a host that is blocking it.
//  - lock order is ownerMutex -> latencyReportMutex; nothing takes them in
//    the opposite order. Neither is reachable from processBlock().
class SilentiumAudioProcessor::LatencyPoller final : private juce::Timer
{
public:
    explicit LatencyPoller (SilentiumAudioProcessor& ownerIn) : owner (&ownerIn)
    {
        ++liveLatencyPollerCount;

        // Without a MessageManager (headless/offline host) no callback could
        // ever be delivered and startTimer() would assert; prepareToPlay()
        // still reports the latency in that case.
        if (juce::MessageManager::getInstanceWithoutCreating() != nullptr)
            startTimer (SilentiumAudioProcessor::latencyPollIntervalMs);
    }

    ~LatencyPoller() override
    {
        stopTimer();
        --liveLatencyPollerCount;
    }

    // Called from ~SilentiumAudioProcessor() on whatever thread the host
    // deletes the plugin on, before any processor member is destroyed.
    static void retire (std::unique_ptr<LatencyPoller> poller)
    {
        if (poller == nullptr)
            return;

        poller->detach();

        if (juce::MessageManager::getInstanceWithoutCreating() == nullptr
            || juce::MessageManager::existsAndIsLockedByCurrentThread())
            return; // poller is stopped and destroyed right here, safely

        // Any other thread: hand the (now inert) Timer to the message thread,
        // which stops and deletes it. The lambda captures a raw pointer on
        // purpose: if the post fails (message manager shutting down) the
        // lambda is destroyed unrun, and this thread cannot stop the Timer
        // safely (stopTimer() off the message thread does not wait for a
        // callback already dispatched, and a callback may still be running).
        // Deleting it here could then be a use-after-free, so in that case
        // the small, inert object is leaked deliberately at shutdown.
        auto* raw = poller.release();

        if (! juce::MessageManager::callAsync ([raw] { delete raw; }))
        {
            // Intentional leak: see above. It stays counted as live.
        }
    }

private:
    void detach()
    {
        const std::lock_guard<std::mutex> lock (ownerMutex);
        owner = nullptr;
    }

    void timerCallback() override
    {
        const std::lock_guard<std::mutex> lock (ownerMutex);

        if (owner != nullptr)
            owner->publishEngineLatency();
    }

    std::mutex ownerMutex;
    SilentiumAudioProcessor* owner = nullptr;
};

//==============================================================================
SilentiumAudioProcessor::SilentiumAudioProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput ("Input", juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)
                          // Optional external sidechain input, disabled by default so
                          // existing sessions/hosts see no behaviour change until a user
                          // explicitly enables it in their host's routing matrix. See
                          // isBusesLayoutSupported() and processBlock() for how a
                          // disabled/unconnected sidechain falls back to self-detection.
                          .withInput ("Sidechain", juce::AudioChannelSet::stereo(), false)),
      apvtsOwner (makeApvts (*this)),
      apvts (*apvtsOwner),
      presetManager (apvts, makePresetManagerConfig(), makeFactoryPresetAssets())
{
    thresholdDb = apvts.getRawParameterValue (ParamIDs::threshold);
    attackMs = apvts.getRawParameterValue (ParamIDs::attack);
    holdMs = apvts.getRawParameterValue (ParamIDs::hold);
    releaseMs = apvts.getRawParameterValue (ParamIDs::release);
    rangeDb = apvts.getRawParameterValue (ParamIDs::range);
    lookaheadMs = apvts.getRawParameterValue (ParamIDs::lookahead);
    scHighpassHz = apvts.getRawParameterValue (ParamIDs::scHighpass);
    scLowpassHz = apvts.getRawParameterValue (ParamIDs::scLowpass);
    kneeDb = apvts.getRawParameterValue (ParamIDs::knee);
    duckMode = apvts.getRawParameterValue (ParamIDs::duck);
    listenMode = apvts.getRawParameterValue (ParamIDs::listen);
    ratio = apvts.getRawParameterValue (ParamIDs::ratio);
    hysteresisDb = apvts.getRawParameterValue (ParamIDs::hysteresis);
    detectorChoice = apvts.getRawParameterValue (ParamIDs::detector);
    scSlopeChoice = apvts.getRawParameterValue (ParamIDs::scSlope);
    smoothOpen = apvts.getRawParameterValue (ParamIDs::smoothOpen);
    releaseShapeChoice = apvts.getRawParameterValue (ParamIDs::releaseShape);

    jassert (thresholdDb != nullptr);
    jassert (attackMs != nullptr);
    jassert (holdMs != nullptr);
    jassert (releaseMs != nullptr);
    jassert (rangeDb != nullptr);
    jassert (lookaheadMs != nullptr);
    jassert (scHighpassHz != nullptr);
    jassert (scLowpassHz != nullptr);
    jassert (kneeDb != nullptr);
    jassert (duckMode != nullptr);
    jassert (listenMode != nullptr);
    jassert (ratio != nullptr);
    jassert (hysteresisDb != nullptr);
    jassert (detectorChoice != nullptr);
    jassert (scSlopeChoice != nullptr);
    jassert (smoothOpen != nullptr);
    jassert (releaseShapeChoice != nullptr);

    // M2 default resolution: user "Default" preset > factory "Default"
    // preset > the ParameterLayout defaults apvts was just constructed
    // with above (see PresetManager::applyStartupDefault()'s docs).
    presetManager.applyStartupDefault();

    // v0.4.0 F6: publishes live Lookahead changes to the host from the
    // message thread (see LatencyPoller / publishEngineLatency()).
    latencyPoller = std::make_unique<LatencyPoller> (*this);
}

SilentiumAudioProcessor::~SilentiumAudioProcessor()
{
    // Must run before any member is destroyed: severs the poller's pointer to
    // this object (waiting out at most one in-flight callback body) and hands
    // the Timer itself to the message thread for destruction.
    LatencyPoller::retire (std::move (latencyPoller));
}

int SilentiumAudioProcessor::getLiveLatencyPollerCount() noexcept
{
    return liveLatencyPollerCount.load();
}

int SilentiumAudioProcessor::getLiveApvtsCount() noexcept
{
    return liveApvtsCount.load();
}

//==============================================================================
// Destroys the APVTS on the message thread (issue #66).
//
// JUCE 8.0.18 facts this relies on (juce_AudioProcessorValueTreeState.cpp,
// juce_Timer.cpp/.h, juce_MessageManager.cpp):
//  - the APVTS constructor calls startTimerHz (10) and timerCallback()
//    re-arms with startTimer() every time, so the timer never goes idle and
//    there is nothing to quiesce;
//  - ~APVTS() calls stopTimer(), which writes the plain int timerPeriodMs that
//    the message thread's callback also writes via startTimer(), and "will
//    return without waiting for the current [callback] to finish"
//    (juce_Timer.h), so doing it on another thread is a data race and can
//    overlap a dispatched callback;
//  - Timer callbacks run on the message thread, so deleting the APVTS ON the
//    message thread serialises it against every callback: after
//    stopTimer() there, no further callback can start and none is running;
//  - the parameters are owned by the AudioProcessor base class, and each
//    ParameterAdapter removes itself from its parameter in ~APVTS(). The
//    APVTS must therefore be destroyed before ~AudioProcessor(); deleting it
//    after the processor (a plain fire-and-forget hand-off) would be a
//    use-after-free. Hence this runs from a member's destructor and the
//    destroying thread waits for the message thread to finish.
//
// Cases:
//  1. Message thread, a thread holding the MessageManagerLock, or no
//     MessageManager at all (no callback can ever be delivered): delete inline.
//  2. Any other thread: post the deletion with callAsync() and wait for it,
//     but only up to apvtsRetireTimeoutMs. The host may be blocking the message
//     thread on this very thread, so an unbounded wait could deadlock.
//       - completed in time (the normal case; the message thread is idle and
//         answers within microseconds): done, no race;
//       - the task has started but not finished: wait without a bound - it is
//         running bounded code (~APVTS) on a live message thread and holds
//         nothing this thread owns, and returning now would let the processor
//         die under it;
//       - the task never started before the deadline (message thread stalled
//         or blocked): cancel it (it becomes a no-op) and delete here. This is
//         exactly the pre-fix behaviour, accepted as a degraded mode: while the
//         message thread is stalled it is not running our callback either, so
//         the only residual exposure is the stopTimer() race if it resumes
//         inside the APVTS callback at the same moment;
//       - callAsync() fails (message queue shutting down): no callback will be
//         delivered any more, delete inline.
void SilentiumAudioProcessor::ApvtsDeleter::operator() (juce::AudioProcessorValueTreeState* state) const noexcept
{
    if (state == nullptr)
        return;

    auto* messageManager = juce::MessageManager::getInstanceWithoutCreating();

    if (messageManager == nullptr || messageManager->currentThreadHasLockedMessageManager())
    {
        deleteApvts (state);
        return;
    }

    auto handoff = std::make_shared<ApvtsHandoff>();

    const bool posted = juce::MessageManager::callAsync ([handoff, state]
    {
        {
            const std::lock_guard<std::mutex> lock (handoff->mutex);

            if (handoff->state != ApvtsHandoff::State::pending)
                return; // cancelled by a destroying thread that gave up waiting

            handoff->state = ApvtsHandoff::State::running;
        }

        deleteApvts (state);

        {
            const std::lock_guard<std::mutex> lock (handoff->mutex);
            handoff->state = ApvtsHandoff::State::done;
        }

        handoff->condition.notify_all();
    });

    if (! posted)
    {
        deleteApvts (state);
        return;
    }

    std::unique_lock<std::mutex> lock (handoff->mutex);

    const auto isDone = [&] { return handoff->state == ApvtsHandoff::State::done; };

    if (handoff->condition.wait_for (lock, std::chrono::milliseconds (apvtsRetireTimeoutMs), isDone))
        return;

    if (handoff->state == ApvtsHandoff::State::pending)
    {
        handoff->state = ApvtsHandoff::State::cancelled;
        lock.unlock();
        deleteApvts (state);
        return;
    }

    handoff->condition.wait (lock, isDone);
}

//==============================================================================
juce::AudioProcessorValueTreeState::ParameterLayout SilentiumAudioProcessor::createParameterLayout()
{
    return slnt::createParameterLayout();
}

//==============================================================================
const juce::String SilentiumAudioProcessor::getName() const
{
    return JucePlugin_Name;
}

bool SilentiumAudioProcessor::acceptsMidi() const
{
    return false;
}

bool SilentiumAudioProcessor::producesMidi() const
{
    return false;
}

bool SilentiumAudioProcessor::isMidiEffect() const
{
    return false;
}

double SilentiumAudioProcessor::getTailLengthSeconds() const
{
    return 0.0;
}

int SilentiumAudioProcessor::getNumPrograms()
{
    return 1;
}

int SilentiumAudioProcessor::getCurrentProgram()
{
    return 0;
}

void SilentiumAudioProcessor::setCurrentProgram (int)
{
}

const juce::String SilentiumAudioProcessor::getProgramName (int)
{
    return {};
}

void SilentiumAudioProcessor::changeProgramName (int, const juce::String&)
{
}

//==============================================================================
void SilentiumAudioProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    juce::dsp::ProcessSpec spec;
    spec.sampleRate = sampleRate;
    spec.maximumBlockSize = static_cast<juce::uint32> (samplesPerBlock);
    spec.numChannels = static_cast<juce::uint32> (getTotalNumOutputChannels());

    // Seed the engine's parameters from the current APVTS state before
    // prepare() derives the lookahead delay/latency and primes the sidechain
    // filter coefficients, so the very first block after prepareToPlay()
    // already reflects the host/session's actual parameter values rather
    // than the engine's built-in defaults.
    applyParametersToEngine();

    engine.prepare (spec);

    // Lookahead is the only source of the plugin's reported latency; the
    // main signal path is delayed internally by GateEngine (see
    // docs/architecture.md). A live Lookahead change (v0.4.0 F6) is applied
    // by GateEngine immediately, crossfaded, on the audio thread - this call
    // just reports whatever GateEngine is applying right now (structural, at
    // prepare time, or live) to the host; see publishEngineLatency() for the
    // equivalent live hand-off.
    //
    // latencyReportMutex: this call - and the AudioProcessor::
    // getLatencySamples()/setLatencySamples() state it touches - can run
    // concurrently with publishEngineLatency()'s own use of the same JUCE state,
    // since prepareToPlay() is called by the host on whatever thread it
    // chooses while publishEngineLatency() runs on the real message thread. See
    // the class-level comment on latencyReportMutex in PluginProcessor.h and
    // tests/CrossThreadReprepareTests.cpp.
    {
        const std::lock_guard<std::mutex> lock (latencyReportMutex);
        setLatencySamples (engine.getLatencySamples());
    }
}

void SilentiumAudioProcessor::applyParametersToEngine()
{
    engine.setThresholdDb (thresholdDb->load (std::memory_order_relaxed));
    engine.setAttackMs (attackMs->load (std::memory_order_relaxed));
    engine.setHoldMs (holdMs->load (std::memory_order_relaxed));
    engine.setReleaseMs (releaseMs->load (std::memory_order_relaxed));
    engine.setRangeDb (rangeDb->load (std::memory_order_relaxed));
    engine.setLookaheadMs (lookaheadMs->load (std::memory_order_relaxed));
    engine.setScHighpassHz (scHighpassHz->load (std::memory_order_relaxed));
    engine.setScLowpassHz (scLowpassHz->load (std::memory_order_relaxed));
    engine.setKneeDb (kneeDb->load (std::memory_order_relaxed));
    engine.setDuckingMode (duckMode->load (std::memory_order_relaxed) >= 0.5f);
    engine.setListenMode (listenMode->load (std::memory_order_relaxed) >= 0.5f);

    // v0.4.0. The choice parameters' raw APVTS value is the selected index as
    // a float, so each is compared against the index constant that names it
    // (ParamIDs.h's ParamConstants) rather than against a bare number.
    engine.setRatio (ratio->load (std::memory_order_relaxed));
    engine.setHysteresisDb (hysteresisDb->load (std::memory_order_relaxed));
    engine.setDetectorMode (juce::roundToInt (detectorChoice->load (std::memory_order_relaxed)) == ParamConstants::detectorRms);
    engine.setScSlope24 (juce::roundToInt (scSlopeChoice->load (std::memory_order_relaxed)) == ParamConstants::scSlope24);
    engine.setSmoothOpen (smoothOpen->load (std::memory_order_relaxed) >= 0.5f);
    engine.setReleaseShapeLinear (juce::roundToInt (releaseShapeChoice->load (std::memory_order_relaxed)) == ParamConstants::releaseShapeLinear);
}

void SilentiumAudioProcessor::releaseResources()
{
}

void SilentiumAudioProcessor::reset()
{
    engine.reset();

    // Idle-rest fix: many hosts call reset() on transport stop/suspend, a
    // point after which processBlock() may not fire again for an arbitrary
    // amount of time - without this, a loud reading captured in the last
    // block right before the stop would persist on the meters indefinitely.
    // Re-parking both atomics to the same <= -20 dB floor the constructor's
    // own defaults use (see PluginProcessor.h's docs) converges the GUI
    // needles back to the -20 tick as soon as the editor's next timer tick
    // reads them, independent of whatever the engine was doing a moment ago.
    meterGainReductionDb.store (-100.0f, std::memory_order_relaxed);
    meterInputLevelDb.store (-100.0f, std::memory_order_relaxed);
}

bool SilentiumAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto mono = juce::AudioChannelSet::mono();
    const auto stereo = juce::AudioChannelSet::stereo();
    const auto disabled = juce::AudioChannelSet::disabled();

    const auto mainOut = layouts.getMainOutputChannelSet();
    const auto mainIn = layouts.getMainInputChannelSet();

    if (mainOut != mono && mainOut != stereo)
        return false;

    if (mainOut != mainIn)
        return false;

    // The optional sidechain input (bus index 1) may be disabled entirely -
    // the common case, and the one every host defaults to - or mono/stereo,
    // independent of the main bus's own channel count: a mono kick-drum
    // sidechain triggering a stereo guitar gate is a normal use case.
    if (layouts.inputBuses.size() > 1)
    {
        const auto sidechainSet = layouts.inputBuses.getReference (1);

        if (sidechainSet != disabled && sidechainSet != mono && sidechainSet != stereo)
            return false;
    }

    return true;
}

void SilentiumAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    processInternal (buffer, false);
}

void SilentiumAudioProcessor::processBlockBypassed (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    processInternal (buffer, true);
}

void SilentiumAudioProcessor::processInternal (juce::AudioBuffer<float>& buffer, bool bypassed)
{
    juce::ScopedNoDenormals noDenormals;

    // The main bus is constrained to in == out (mono or stereo, see
    // isBusesLayoutSupported()), so getBusBuffer() for bus 0 returns the
    // exact same channel range for both directions - this is the correct,
    // allocation-free way to get a view restricted to just the main bus's
    // channels even when the optional sidechain bus (bus 1, input-only)
    // widens the combined `buffer` passed in by the host beyond the main
    // bus's own channel count.
    auto mainBuffer = getBusBuffer (buffer, false, 0);

    applyParametersToEngine();

    juce::dsp::AudioBlock<float> mainBlock (mainBuffer);

    // Sidechain (bus 1, input-only): getBusBuffer() safely returns a
    // zero-channel view whenever the bus doesn't exist, is disabled (the
    // default - see the constructor), or the host simply hasn't connected
    // anything to it, so GateEngine's fallback to self-detection (see
    // GateEngine::process()) covers all of those "no sidechain" cases with
    // no extra branching needed here.
    auto sidechainBuffer = getBusBuffer (buffer, true, 1);
    juce::dsp::AudioBlock<float> sidechainBlock (sidechainBuffer);
    const auto* sidechainBlockPtr = sidechainBlock.getNumChannels() > 0 ? &sidechainBlock : nullptr;

    // M3 GUI metering, input side: the block's peak level BEFORE the gate
    // is applied (so the meter shows what is driving the detector, not the
    // already-gated output). getMagnitude() is a simple allocation-free
    // scan; skipped for zero-sample blocks so the last real level holds
    // rather than collapsing to the floor.
    const auto numSamples = mainBuffer.getNumSamples();

    if (numSamples > 0 && mainBuffer.getNumChannels() > 0)
    {
        // The meter reads the input before the engine sanitises it, and a
        // non-finite level would stick in the needle's smoothing.
        const auto levelDb = juce::Decibels::gainToDecibels (mainBuffer.getMagnitude (0, numSamples), -100.0f);

        if (std::isfinite (levelDb))
            meterInputLevelDb.store (levelDb, std::memory_order_relaxed);
    }

    engine.process (mainBlock, sidechainBlockPtr, bypassed);

    if (bypassed)
    {
        // Nothing is being attenuated, whatever the gate is doing inside.
        meterGainReductionDb.store (0.0f, std::memory_order_relaxed);
        meterGainReductionMinDb.store (0.0f, std::memory_order_relaxed);
        meterGainReductionMaxDb.store (0.0f, std::memory_order_relaxed);
        return;
    }

    // Gain-reduction side, read after process() so it reflects this block's
    // final ramp position.
    meterGainReductionDb.store (engine.getCurrentGainDb(), std::memory_order_relaxed);

    // v0.4.0 F7: plus the extrema actually reached inside the block, which
    // the block-boundary value above cannot show.
    meterGainReductionMinDb.store (engine.getBlockMinGainDb(), std::memory_order_relaxed);
    meterGainReductionMaxDb.store (engine.getBlockMaxGainDb(), std::memory_order_relaxed);
}

void SilentiumAudioProcessor::publishEngineLatency()
{
    // v0.4.0 F6. The engine moves its applied lookahead delay immediately
    // (crossfaded, on the audio thread) and publishes the new value; the host
    // must be told about it, but setLatencySamples()/updateHostDisplay() are
    // message-thread-only. This is that hand-off, and it is one of two places
    // (the other is prepareToPlay()) the reported latency changes.
    //
    // latencyReportMutex (see PluginProcessor.h and
    // tests/CrossThreadReprepareTests.cpp): this method is always the real
    // JUCE message thread (juce::Timer's contract), but prepareToPlay() can
    // run on a different, host-chosen thread and touches the exact same
    // AudioProcessor::getLatencySamples()/setLatencySamples() state, which is
    // not internally thread-safe - so the two are serialised here. Never
    // taken by processBlock(), so no lock is added to the audio thread.
    const std::lock_guard<std::mutex> lock (latencyReportMutex);

    const auto engineLatency = engine.getLatencySamples();

    if (engineLatency != getLatencySamples())
        setLatencySamples (engineLatency);
}

//==============================================================================
bool SilentiumAudioProcessor::hasEditor() const
{
    return true;
}

juce::AudioProcessorEditor* SilentiumAudioProcessor::createEditor()
{
    return new SilentiumAudioProcessorEditor (*this);
}

//==============================================================================
void SilentiumAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    const auto state = apvts.copyState();
    const std::unique_ptr<juce::XmlElement> xml (state.createXml());

    // v0.4.0: stamp the schema version onto the root element. It is written
    // as an XML attribute rather than as a ValueTree property so it never
    // appears as a phantom entry in the APVTS state itself, and so an older
    // build - which knows nothing about it - simply ignores it and loads the
    // parameters as usual.
    xml->setAttribute (stateVersionAttribute, currentStateVersion);

    copyXmlToBinary (*xml, destData);
}

void SilentiumAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    const std::unique_ptr<juce::XmlElement> xmlState (getXmlFromBinary (data, sizeInBytes));

    if (xmlState == nullptr || ! xmlState->hasTagName (apvts.state.getType()))
        return;

    // A state written before v0.4.0 carries no version attribute; treat it as
    // schema 1.
    const auto stateVersion = xmlState->getIntAttribute (stateVersionAttribute, 1);

    switch (stateVersion)
    {
        case 1:
            // v0.3.x and earlier. No transform: every parameter v0.4.0 added
            // defaults to its exact-neutral value, and APVTS leaves absent
            // parameters at their defaults - so simply replacing the state
            // reproduces the old session's rendering exactly. This is
            // asserted against a render captured from an actual v0.3.x build
            // in tests/StateTests.cpp, not merely assumed.
            break;

        case currentStateVersion:
            break;

        default:
            // A state from a FUTURE build. APVTS already ignores parameter
            // IDs it does not know and keeps its own defaults for the ones
            // the file omits, so loading it is the best available behaviour -
            // strictly better than refusing and leaving the user with
            // whatever happened to be dialled in.
            break;
    }

    // "nan" and "inf" parse as numbers and pass through the parameter ranges'
    // clamping. Drop such entries so the parameter falls back to its default.
    for (auto* child = xmlState->getFirstChildElement(); child != nullptr;)
    {
        auto* next = child->getNextElement();

        if (child->hasAttribute ("value") && ! std::isfinite (static_cast<float> (child->getDoubleAttribute ("value"))))
            xmlState->removeChildElement (child, true);

        child = next;
    }

    apvts.replaceState (juce::ValueTree::fromXml (*xmlState));
}

//==============================================================================
// This creates new instances of the plugin.
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new SilentiumAudioProcessor();
}
