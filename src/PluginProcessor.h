#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>

#include "dsp/GateEngine.h"
#include "presets/PresetManager.h"

#include <memory>
#include <mutex>

// Silentium: a tight lookahead noise gate with hysteresis, for silencing amp
// hiss/hum between palm-muted chugs. Signal flow lives in GateEngine
// (src/dsp) so it stays unit-testable independent of this AudioProcessor;
// this class is just APVTS + host plumbing around it.
class SilentiumAudioProcessor final : public juce::AudioProcessor
{
public:
    SilentiumAudioProcessor();
    ~SilentiumAudioProcessor() override;

    //==============================================================================
    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    void reset() override;

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;

    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    // Delays the dry signal by the reported latency, so bypassing does not
    // shift the track against the host's delay compensation.
    void processBlockBypassed (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    //==============================================================================
    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override;

    //==============================================================================
    const juce::String getName() const override;

    bool acceptsMidi() const override;
    bool producesMidi() const override;
    bool isMidiEffect() const override;
    double getTailLengthSeconds() const override;

    //==============================================================================
    int getNumPrograms() override;
    int getCurrentProgram() override;
    void setCurrentProgram (int index) override;
    const juce::String getProgramName (int index) override;
    void changeProgramName (int index, const juce::String& newName) override;

    //==============================================================================
    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

private:
    // APVTS LIFETIME (issue #66). juce::AudioProcessorValueTreeState privately
    // derives from juce::Timer, starts a 10 Hz timer in its constructor and
    // re-arms it from every callback (JUCE 8.0.18
    // juce_AudioProcessorValueTreeState.cpp), so it is ALWAYS running.
    // Destroying it on a thread other than the message thread therefore races
    // stopTimer() against a dispatched callback (data race on Timer::
    // timerPeriodMs, and a callback in flight can touch the destroyed object).
    //
    // The APVTS is owned here, on the heap, with a deleter that always runs the
    // actual destruction on the message thread (see ApvtsDeleter::operator()
    // in the .cpp for the bounded hand-off and its fallback). It cannot simply
    // be handed off and forgotten: the parameters belong to the AudioProcessor
    // base (addParameter -> parameterTree) and ~APVTS removes its listeners from
    // them, so it has to be gone before ~AudioProcessor runs. A member's
    // destructor is the right place: it runs after presetManager (declared
    // below, a listener on the APVTS) is gone and before the base class is.
    struct ApvtsDeleter
    {
        void operator() (juce::AudioProcessorValueTreeState* state) const noexcept;
    };

    std::unique_ptr<juce::AudioProcessorValueTreeState, ApvtsDeleter> apvtsOwner;

public:
    // Reference to the heap-owned APVTS above, so every user keeps writing
    // `processor.apvts.xyz` unchanged. Declared after apvtsOwner on purpose.
    juce::AudioProcessorValueTreeState& apvts;

    // M2 preset system (.scaffold/specs/preset-system-m2.md,
    // src/presets/PresetManager.h). Constructed after apvts (its
    // constructor registers APVTS parameter listeners) and public so
    // SilentiumAudioProcessorEditor's PresetBar can talk to it directly -
    // the same "processor owns it, editor references it" pattern apvts
    // itself already uses.
    basilica::presets::PresetManager presetManager;

    // M3 GUI metering (src/gui/AnalogMeter.h): instantaneous values written
    // once per processBlock() with plain relaxed atomic stores (no locks/
    // allocation on the audio thread) and polled from the editor's timer.
    // Ballistic smoothing happens entirely on the GUI side (AnalogMeter),
    // never here.
    //
    // Gain reduction: the gate's currently applied gain in dB (0 = fully
    // open, negative = attenuating towards Range).
    float getGainReductionDb() const noexcept { return meterGainReductionDb.load (std::memory_order_relaxed); }

    // Input level: the current block's peak level in dBFS, measured on the
    // main input before the gate is applied (floored at -100 dB for silent/
    // empty blocks).
    float getInputLevelDb() const noexcept { return meterInputLevelDb.load (std::memory_order_relaxed); }

    // v0.4.0 F7 telemetry: the deepest and shallowest gain the gate actually
    // applied anywhere inside the last processed block, rather than only its
    // value at the block boundary. getGainReductionDb() above still reports
    // that boundary value, unchanged, so existing metering keeps working.
    float getGainReductionMinDb() const noexcept { return meterGainReductionMinDb.load (std::memory_order_relaxed); }
    float getGainReductionMaxDb() const noexcept { return meterGainReductionMaxDb.load (std::memory_order_relaxed); }

    // Consumer side of the engine's lock-free gain-reduction history ring
    // (see GateEngine::GainReductionHistory). Nothing in v0.4.0 reads it in
    // production; it ships tested so the display work that will consume it is
    // a pure addition.
    GateEngine::GainReductionHistory& getGainReductionHistory() noexcept { return engine.getGainReductionHistory(); }

    // How often the message thread checks whether the engine's applied
    // lookahead delay has moved (see publishEngineLatency()). Comfortably inside the
    // 100 ms bound the live-lookahead test asserts.
    static constexpr int latencyPollIntervalMs = 25;

    // Version marker written into the saved state's root element, and the
    // schema the current build produces.
    //
    //   (absent) - v0.3.x and earlier. No transform is needed on load: every
    //              parameter v0.4.0 added defaults to the value that
    //              reproduces v0.3.x behaviour, so APVTS leaving the absent
    //              keys at their defaults IS the migration.
    //   2        - v0.4.0.
    //
    // The switch in setStateInformation() exists so a future schema change
    // has an obvious, already-tested seam to hang a real transform on.
    // Public so tests can assert the marker rather than re-hardcoding it.
    static constexpr const char* stateVersionAttribute = "stateVersion";
    static constexpr int currentStateVersion = 2;

    // Number of latency pollers (see LatencyPoller below) that are alive,
    // including ones retired by a destroyed processor whose destruction is
    // still queued for the message thread. Test observability only.
    static int getLiveLatencyPollerCount() noexcept;

    // Number of APVTS instances that are alive. A destroyed processor's APVTS
    // is gone before its destructor returns (that is the point of the
    // hand-off), so tests can assert this immediately. Test observability only.
    static int getLiveApvtsCount() noexcept;

    // Upper bound on how long ~SilentiumAudioProcessor() waits for the message
    // thread to destroy the APVTS when it is destroyed on any other thread. See
    // ApvtsDeleter::operator() for why a bound is needed and what happens when
    // it expires.
    static constexpr int apvtsRetireTimeoutMs = 1000;

private:
    // Message-thread poll that publishes a live Lookahead change to the host
    // (LatencyPoller::timerCallback() -> publishEngineLatency()).
    //
    // The brief called for juce::AsyncUpdater here. That was changed
    // deliberately: AsyncUpdater::triggerAsyncUpdate() would have to be
    // called from processBlock(), and it posts to the MessageManager's queue,
    // which takes a CriticalSection and can grow (allocate) its backing
    // array. Neither is permissible on the audio thread, and the allocation
    // guard in tests/RobustnessTests.cpp asserts exactly that. Polling an
    // atomic from a timer keeps the contract the brief actually specifies -
    // setLatencySamples() is only ever called on the message thread, and the
    // host is notified promptly - with a hard real-time guarantee on the
    // producing side: the audio thread's entire contribution is one relaxed
    // atomic store inside GateEngine.
    //
    // CROSS-THREAD HARDENING (see tests/CrossThreadReprepareTests.cpp for the
    // full writeup - this mirrors the fix shipped for the equivalent bug
    // class in sibling plugins Nave, PR #28, and Triptych). Avoiding
    // AsyncUpdater above closes the audio-thread-allocation hazard, but it
    // does NOT close the underlying cross-thread hazard that bug class is
    // really about: two unsynchronised entry points reaching
    // message-thread-oriented host-notification state. publishEngineLatency() is
    // always the real JUCE message thread (juce::Timer's own contract), but
    // prepareToPlay() is called by the host on WHATEVER thread it chooses -
    // the VST3/AU contract guarantees only that it is not the audio thread,
    // not that it is JUCE's message thread - and it ALSO calls
    // AudioProcessor::setLatencySamples()/getLatencySamples() directly
    // (see prepareToPlay()). Both of those touch a plain, non-atomic int
    // inside juce::AudioProcessor with no internal synchronisation, so
    // calling them concurrently from publishEngineLatency() and a differently-
    // threaded prepareToPlay() is a genuine data race on JUCE's own state -
    // confirmed with ThreadSanitizer. latencyReportMutex below serialises
    // exactly those two entry points; it is never taken by processBlock()
    // (or anything it calls), so this adds no lock/allocation to the audio
    // thread - the real-time guarantee above is unchanged.
    std::mutex latencyReportMutex;

    // The former timerCallback() body: copies the engine's applied latency to
    // the host. Only ever called by LatencyPoller on the message thread.
    void publishEngineLatency();

    // TIMER LIFETIME (SILENTIUM-06). The processor used to derive from
    // juce::Timer. Hosts delete plugin instances on arbitrary threads and
    // without the MessageManagerLock (JUCE 8.0.18 JuceAU::~JuceAU just does
    // `juceFilter = nullptr`), and juce::Timer::stopTimer() from another
    // thread "will return without waiting for the current [callback] to
    // finish" (juce_Timer.h) - so a 25 ms callback already dispatched by the
    // message thread could still run against a half-destroyed processor.
    // The timer therefore lives in a separate heap object (defined in the
    // .cpp) that only holds a mutex-guarded pointer back to the processor:
    // the destructor severs that pointer first (blocking only for the
    // duration of one in-flight callback body, never for the message
    // thread), and the timer object itself is then stopped and deleted on
    // the message thread (inline when already there, otherwise via
    // MessageManager::callAsync). Nothing here is reachable from processBlock().
    class LatencyPoller;

    GateEngine engine;

    // Idle-rest fix: BOTH meter atomics must default (and, via reset()
    // below, re-converge) to a value at/below -20 dB, the AnalogMeter dial's
    // own tick-table floor (AnalogMeter.cpp's `ticks.front() == {-20dB,
    // -26.80deg}`, clamped for anything <= -20 - see AnalogMeter::
    // tickAngleDegreesForDb()) - so a freshly opened editor's needles rest
    // exactly on the -20 tick before the engine has ever run, rather than
    // wherever the previous default happened to map to.
    //
    // meterGainReductionDb previously defaulted to 0.0f (unity/fully-open),
    // which maps to the dial's 0dB tick (+18.02deg) - visibly NOT at rest -
    // for every instance between construction and this processor's own
    // first processBlock() call (the gap a real host's editor spends before
    // its first ~33ms GUI timer tick even asks). -100.0f matches
    // meterInputLevelDb's own long-standing floor convention and GateEngine's
    // closed-gate output range (Range defaults to -60dB, see
    // ParameterLayout.cpp - always <= -20 for any in-range Range value).
    std::atomic<float> meterGainReductionDb { -100.0f };
    std::atomic<float> meterInputLevelDb { -100.0f };
    std::atomic<float> meterGainReductionMinDb { 0.0f };
    std::atomic<float> meterGainReductionMaxDb { 0.0f };

    // Raw atomic pointers into the APVTS-managed parameter values, resolved
    // once at construction time so processBlock() never has to search for
    // them (no allocation/locks on the audio thread).
    std::atomic<float>* thresholdDb = nullptr;
    std::atomic<float>* attackMs = nullptr;
    std::atomic<float>* holdMs = nullptr;
    std::atomic<float>* releaseMs = nullptr;
    std::atomic<float>* rangeDb = nullptr;
    std::atomic<float>* lookaheadMs = nullptr;
    std::atomic<float>* scHighpassHz = nullptr;
    std::atomic<float>* scLowpassHz = nullptr;
    std::atomic<float>* kneeDb = nullptr;
    std::atomic<float>* duckMode = nullptr;
    std::atomic<float>* listenMode = nullptr;

    // v0.4.0 parameters (see src/params/ParameterIds.h).
    std::atomic<float>* ratio = nullptr;
    std::atomic<float>* hysteresisDb = nullptr;
    std::atomic<float>* detectorChoice = nullptr;
    std::atomic<float>* scSlopeChoice = nullptr;
    std::atomic<float>* smoothOpen = nullptr;
    std::atomic<float>* releaseShapeChoice = nullptr;

    // Pushes every current parameter value into the engine. Called from
    // prepareToPlay() (before prepare() derives the lookahead delay) and once
    // per processBlock(); factored out so those two call sites cannot drift
    // apart and leave a parameter applied in one path but not the other.
    void applyParametersToEngine();

    void processInternal (juce::AudioBuffer<float>& buffer, bool bypassed);

    // Declared last on purpose: destroyed first if the destructor body ever
    // fails to retire it, so it can never outlive the members it polls.
    std::unique_ptr<LatencyPoller> latencyPoller;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (SilentiumAudioProcessor)
};
