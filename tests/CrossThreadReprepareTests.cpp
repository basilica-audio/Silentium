#include "PluginProcessor.h"
#include "params/ParameterIds.h"
#include "TestHelpers.h"

#include <catch2/catch_test_macros.hpp>
#include <juce_events/juce_events.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

// Regression coverage for the cross-thread bug class fixed in sibling plugins
// Nave (basilica-audio/nave#28) and Triptych: message-thread-oriented host-
// notification state reachable from two unsynchronised entry points - the
// host's own prepareToPlay()-calling thread (not guaranteed to be JUCE's
// message thread) and JUCE's real message thread.
//
// SILENTIUM'S SHAPE IS DIFFERENT FROM NAVE'S AND TRIPTYCH'S, ON PURPOSE.
// Both of those use juce::AsyncUpdater to report a live Lookahead-driven
// latency change to the host. Silentium's own class-level comment on
// timerCallback() (PluginProcessor.h) explains why it does NOT: v0.4.0's live
// Lookahead reconfiguration (F6) needs to publish a new applied delay from
// processBlock() every block it changes, and AsyncUpdater::
// triggerAsyncUpdate() posts to the MessageManager's queue - which takes a
// CriticalSection and can grow (allocate) its backing array. Neither is
// permitted on the audio thread (tests/RobustnessTests.cpp's allocation
// guard asserts exactly that). So Silentium instead has GateEngine publish
// its applied delay as a plain atomic (GateEngine::latencySamples, already
// atomic - see GateEngine.h), and SilentiumAudioProcessor polls it from a
// juce::Timer (timerCallback(), every latencyPollIntervalMs = 25 ms) instead
// of an AsyncUpdater.
//
// THAT CHOICE CLOSES THE AUDIO-THREAD-ALLOCATION HAZARD. IT DOES NOT CLOSE
// THE CROSS-THREAD HAZARD THE NAVE/TRIPTYCH BUG CLASS IS ACTUALLY ABOUT.
// juce::Timer::timerCallback() carries the exact same guarantee
// AsyncUpdater::handleAsyncUpdate() does - always the real JUCE message
// thread - so swapping the notification mechanism does not change the
// threading shape of the bug at all:
//
//   - timerCallback() (PluginProcessor.cpp) - always the real JUCE message
//     thread (juce::Timer's own contract) - reads engine.getLatencySamples()
//     (GateEngine's own atomic - fine on its own) and, if it differs from
//     AudioProcessor::getLatencySamples(), calls AudioProcessor::
//     setLatencySamples().
//   - prepareToPlay() (PluginProcessor.cpp) - called by the host on WHATEVER
//     thread it chooses; the VST3/AU contract guarantees only that this is
//     not the audio thread, NOT that it is JUCE's own message thread - ALSO
//     calls AudioProcessor::getLatencySamples()/setLatencySamples() directly,
//     unconditionally, every time.
//
// Both AudioProcessor::getLatencySamples() and ::setLatencySamples() touch a
// plain, non-atomic int inside juce::AudioProcessor itself (JUCE 8.0.14
// source: ~/.cache/CPM/juce/*/modules/juce_audio_processors_headless/
// processors/juce_AudioProcessor.h declares "int blockSize = 0,
// latencySamples = 0;" as a plain member; juce_AudioProcessor.cpp's
// setLatencySamples() does a bare "if (latencySamples != newLatency) {
// latencySamples = newLatency; ... }" with no lock/atomic anywhere in the
// class). Calling it concurrently from two unsynchronised threads is a
// genuine data race on JUCE's OWN internal state, structurally identical to
// the Nave/Triptych bug even though the notification mechanism (Timer, not
// AsyncUpdater) and the failure mode (a silently corrupted reported-latency
// int, not a crash) both differ.
//
// AUDITED AND RULED OUT AS A SECOND ("RACE B"-SHAPED) HAZARD: unlike
// Triptych, SilentiumAudioProcessor itself has no plain (non-atomic) member
// analogous to Triptych's appliedLookaheadSamples/preparedSampleRate that
// prepareToPlay() writes and processBlock() also reads/writes - every piece
// of processor-level state processBlock() touches (the meter atomics, the
// APVTS raw-value atomics) is already std::atomic. GateEngine's own internal
// prepare()-vs-process() state (sampleRate, numChannels, the delay-crossfade
// bookkeeping, etc.) IS plain, non-atomic memory written by prepare() (called
// from prepareToPlay(), a host-chosen thread) and read by process() (the
// audio thread) - but that is the same prepare()/process() relationship every
// engine in this suite uses (TriptychEngine, CabConvolutionEngine, etc.) and
// is out of this task's chartered scope (the Nave/Triptych bug class is
// specifically about message-thread-oriented host-notification state with
// TWO entry points, not the ordinary single-entry prepare-then-process
// lifecycle every plugin already relies on hosts serialising). Not touched
// here.
//
// THE FIX (src/PluginProcessor.h/.cpp): a std::mutex (latencyReportMutex) now
// guards the AudioProcessor::getLatencySamples()/setLatencySamples() call in
// BOTH prepareToPlay() and timerCallback(), serialising the two entry points
// structurally - exactly as Nave's messageThreadMutex and Triptych's
// asyncHandshakeMutex do for their own equivalents. The mutex is never taken
// by processBlock() (or anything it calls), so no lock/allocation is added
// to the audio thread; the real-time guarantee timerCallback()'s own class
// comment describes is unchanged.
//
// RED-VERIFICATION. Reproduced with a from-scratch ThreadSanitizer build (no
// prior TSan setup existed in this repo's CMake configuration;
// -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1"
// -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" at configure time needed no
// CMakeLists edit): against the pre-fix code, TSan reported the identical
// data-race pair on AudioProcessor::setLatencySamples()/latencySamples
// between prepareToPlay() and timerCallback() that Triptych's own equivalent
// test hit against its prepareToPlay()/handleAsyncUpdate() pair - confirmed
// live and reproducible, not merely theoretical. Against the fixed code, the
// same TSan build ran clean. A plain (non-instrumented) Debug build's stress
// run of this test did not itself crash or produce non-finite output either
// before or after the fix (expected - a corrupted reported-latency int has no
// necessarily-visible symptom outside an instrumented build, same as
// Triptych), so this test's REQUIRE_FALSE(sawNonFiniteOutput) assertion is a
// trip-wire against a worse failure mode, and the mutex fix plus TSan
// evidence are the actual defect-and-fix record - matching this suite's own
// precedent (Nave#28) that the goal is "structurally impossible via
// mutex/ordering," not "empirically rare."
//
// THIS TEST reproduces the concurrent-entry scenario directly: a host thread
// repeatedly reprepares at 44.1k/96k/192k across a small and a large block
// size and processes audio (simulating the host's own prepareToPlay()-
// calling thread, which need not be the message thread), while an automation
// thread drives ParamIDs::lookahead (the live-reconfiguration-relevant
// parameter this bug class targets) via setValueNotifyingHost() from a third
// thread (simulating audio-thread-delivered host automation, which
// processBlock() picks up every block through applyParametersToEngine() and
// GateEngine's own live-lookahead crossfade path), while this test's own
// calling thread - which becomes "the real JUCE message thread" the instant
// it touches MessageManager - pumps runDispatchLoopUntil(1) in a loop so
// timerCallback() actually fires concurrently with the host thread's work,
// exactly as JUCE's own Timer implementation is serviced by the message loop.
// Failures on the two worker threads are recorded into std::atomic<bool>
// flags (REQUIRE() is not thread-safe off the test's own thread) and
// asserted after join().
TEST_CASE ("Concurrent prepareToPlay and automation-driven live Lookahead reprepare survive 44.1k/96k/192k", "[processor][threading]")
{
    SilentiumAudioProcessor processor;
    processor.prepareToPlay (44100.0, 512);

    auto* lookaheadParam = processor.apvts.getParameter (ParamIDs::lookahead);
    auto* scSlopeParam = processor.apvts.getParameter (ParamIDs::scSlope);

    REQUIRE (lookaheadParam != nullptr);
    REQUIRE (scSlopeParam != nullptr);

    std::atomic<bool> stop { false };
    std::atomic<bool> sawNonFiniteOutput { false };

    // Simulates host automation delivered from a non-message thread (real
    // DAWs typically deliver automation from the audio thread). Each
    // setValueNotifyingHost() call is picked up by the next processBlock()'s
    // applyParametersToEngine(), which drives GateEngine's live-lookahead
    // crossfade path (GateEngine::setLookaheadMs()/startPendingDelayCrossfade()) -
    // the audio-thread side of exactly the hand-off timerCallback() then has
    // to publish to the host from the message thread.
    std::thread automationThread ([&]
    {
        int i = 0;

        while (! stop.load (std::memory_order_relaxed))
        {
            // Sweeps the full Lookahead range (0-20 ms per ParameterLayout.cpp)
            // so both up- and down-moves exercise the delay crossfade.
            const auto lookaheadMsValue = static_cast<float> (i % 21);
            const auto scSlopeChoice = static_cast<float> (i % 2);

            lookaheadParam->setValueNotifyingHost (lookaheadParam->convertTo0to1 (lookaheadMsValue));
            scSlopeParam->setValueNotifyingHost (scSlopeParam->convertTo0to1 (scSlopeChoice));

            ++i;
            std::this_thread::yield();
        }
    });

    // Simulates the host's own prepareToPlay()-calling thread, which per the
    // VST3/AU specs is not guaranteed to be JUCE's message thread: reprepares
    // across 44.1k/96k/192k with both a small and a large block size and
    // processes blocks. Catch2's assertion machinery is not meant to be
    // driven from a non-test thread, so failures are recorded into a plain
    // atomic instead of calling REQUIRE() directly.
    std::thread hostThread ([&]
    {
        for (int iteration = 0; iteration < 25; ++iteration)
        {
            for (double sampleRate : { 44100.0, 96000.0, 192000.0 })
            {
                for (int blockSize : { 64, 2048 })
                {
                    processor.prepareToPlay (sampleRate, blockSize);

                    juce::AudioBuffer<float> buffer (2, blockSize);
                    juce::MidiBuffer midi;

                    for (int block = 0; block < 2; ++block)
                    {
                        TestHelpers::fillWithSine (buffer, sampleRate, 220.0);
                        processor.processBlock (buffer, midi);

                        if (! TestHelpers::allSamplesFinite (buffer))
                            sawNonFiniteOutput.store (true, std::memory_order_relaxed);
                    }
                }
            }
        }

        stop.store (true, std::memory_order_relaxed);
    });

    // This test's own calling thread IS "the message thread" (whichever
    // thread first touches MessageManager::getInstance() becomes it, and
    // JUCE asserts if runDispatchLoopUntil() is called from any other
    // thread). Pumping it here is what lets
    // SilentiumAudioProcessor::timerCallback() actually fire, concurrently
    // with the host thread above - exactly as it would in a real host where
    // the JUCE message thread runs independently of whichever thread the
    // host calls prepareToPlay() from.
    while (! stop.load (std::memory_order_relaxed))
        juce::MessageManager::getInstance()->runDispatchLoopUntil (1);

    automationThread.join();
    hostThread.join();

    REQUIRE_FALSE (sawNonFiniteOutput.load());
}

// SILENTIUM-06 (issue #60, second half): timer lifetime vs. host-side
// destruction. The processor used to derive from juce::Timer and call
// stopTimer() in its destructor. JUCE 8.0.18's AU wrapper deletes the
// processor with no MessageManagerLock on a host-chosen thread
// (JuceAU::~JuceAU: `juceFilter = nullptr`), and Timer::stopTimer() from a
// non-message thread does not wait for a callback the message thread has
// already picked up (juce_Timer.h; TimerThread::callTimers() drops its lock
// before calling timerCallback()), so a 25 ms callback could run against a
// half-destroyed processor.
//
// The fix keeps the Timer in a LatencyPoller object that is detached under a
// mutex and then stopped/deleted on the message thread. This test drives that
// lifecycle: several worker threads (never the message thread) construct,
// prepare, automate Lookahead, process and destroy processors in a tight loop
// while this thread - the message thread - pumps the dispatch loop so poller
// callbacks fire concurrently with the destructors. A subset of iterations
// sleeps ~one poll interval so a destructor lands right on a callback.
//
// WHAT THIS HARNESS CANNOT REPRODUCE FAITHFULLY: it is not the real AU
// wrapper, so it cannot show the host's own thread/lock choices, only the
// worst case (destruction off the message thread, no lock). The "no callback
// after destruction" property is established structurally (the poller's owner
// pointer is cleared under ownerMutex before any member dies) and checked
// dynamically only by ASan/TSan builds (a late callback would be a
// use-after-free / race report) plus the poller bookkeeping asserted below;
// the default Debug build alone would very likely not crash even on the
// pre-fix code.
TEST_CASE ("Processors destroyed on non-message threads while timers are in flight retire their poller on the message thread", "[processor][threading][lifetime]")
{
    constexpr int numWorkers = 4;
    constexpr int iterationsPerWorker = 250;

    // Make sure the MessageManager (this thread) exists before workers start,
    // so every processor starts a real timer.
    auto* messageManager = juce::MessageManager::getInstance();
    REQUIRE (messageManager != nullptr);
    REQUIRE (messageManager->isThisTheMessageThread());

    const auto baselinePollers = SilentiumAudioProcessor::getLiveLatencyPollerCount();

    std::atomic<int> workersFinished { 0 };
    std::atomic<int> processorsDestroyed { 0 };
    std::atomic<bool> sawNonFiniteOutput { false };
    std::atomic<bool> sawException { false };

    std::vector<std::thread> workers;

    for (int w = 0; w < numWorkers; ++w)
    {
        workers.emplace_back ([&, w]
        {
            try
            {
                for (int i = 0; i < iterationsPerWorker; ++i)
                {
                    auto processor = std::make_unique<SilentiumAudioProcessor>();
                    processor->prepareToPlay (48000.0, 256);

                    if (auto* lookahead = processor->apvts.getParameter (ParamIDs::lookahead))
                        lookahead->setValueNotifyingHost (lookahead->convertTo0to1 (static_cast<float> ((i + w) % 21)));

                    juce::AudioBuffer<float> buffer (2, 256);
                    juce::MidiBuffer midi;

                    for (int block = 0; block < 3; ++block)
                    {
                        TestHelpers::fillWithSine (buffer, 48000.0, 220.0);
                        processor->processBlock (buffer, midi);

                        if (! TestHelpers::allSamplesFinite (buffer))
                            sawNonFiniteOutput.store (true, std::memory_order_relaxed);
                    }

                    // Every tenth iteration lives for roughly one poll
                    // interval (22-29 ms), so the destructor races a
                    // callback the message thread is dispatching.
                    if (i % 10 == 0)
                        std::this_thread::sleep_for (std::chrono::milliseconds (
                            SilentiumAudioProcessor::latencyPollIntervalMs - 3 + (i / 10 + w) % 8));

                    // prepareToPlay() again right before destruction: the
                    // callback and this call share latencyReportMutex.
                    processor->prepareToPlay (96000.0, 128);

                    processor.reset(); // destroyed on this worker, not the message thread
                    processorsDestroyed.fetch_add (1, std::memory_order_relaxed);
                }
            }
            catch (...)
            {
                sawException.store (true);
            }

            workersFinished.fetch_add (1);
        });
    }

    // This thread is the message thread: pump so poller callbacks and the
    // retired pollers' destruction messages are delivered while workers run.
    while (workersFinished.load() < numWorkers)
        messageManager->runDispatchLoopUntil (1);

    for (auto& worker : workers)
        worker.join();

    REQUIRE_FALSE (sawException.load());
    REQUIRE_FALSE (sawNonFiniteOutput.load());
    REQUIRE (processorsDestroyed.load() == numWorkers * iterationsPerWorker);

    // Every destroyed processor handed its Timer to the message thread; once
    // the queue is drained none may remain.
    const auto deadline = juce::Time::getMillisecondCounter() + 5000;

    while (SilentiumAudioProcessor::getLiveLatencyPollerCount() != baselinePollers
           && juce::Time::getMillisecondCounter() < deadline)
        messageManager->runDispatchLoopUntil (5);

    REQUIRE (SilentiumAudioProcessor::getLiveLatencyPollerCount() == baselinePollers);

    // Keep pumping for a few poll intervals: a stray callback from a retired
    // poller would touch freed processor state here (ASan/TSan trip-wire).
    messageManager->runDispatchLoopUntil (4 * SilentiumAudioProcessor::latencyPollIntervalMs);
    REQUIRE (SilentiumAudioProcessor::getLiveLatencyPollerCount() == baselinePollers);
}

TEST_CASE ("Processor destroyed on the message thread stops its poller immediately", "[processor][threading][lifetime]")
{
    auto* messageManager = juce::MessageManager::getInstance();
    REQUIRE (messageManager->isThisTheMessageThread());

    const auto baselinePollers = SilentiumAudioProcessor::getLiveLatencyPollerCount();

    {
        SilentiumAudioProcessor processor;
        processor.prepareToPlay (44100.0, 512);
        REQUIRE (SilentiumAudioProcessor::getLiveLatencyPollerCount() == baselinePollers + 1);

        messageManager->runDispatchLoopUntil (2 * SilentiumAudioProcessor::latencyPollIntervalMs);
    }

    // Inline path: no queued message needed.
    REQUIRE (SilentiumAudioProcessor::getLiveLatencyPollerCount() == baselinePollers);

    messageManager->runDispatchLoopUntil (2 * SilentiumAudioProcessor::latencyPollIntervalMs);
    REQUIRE (SilentiumAudioProcessor::getLiveLatencyPollerCount() == baselinePollers);
}

// Issue #66: juce::AudioProcessorValueTreeState owns a private 10 Hz Timer
// that is armed from construction and re-armed by every callback. The
// processor therefore holds the APVTS on the heap and destroys it on the
// message thread, from a member destructor (so it is gone before
// ~AudioProcessor() removes the parameters ~APVTS() detaches from).
//
// The first test is the TSan regression: workers destroy processors while the
// message thread pumps, right after an automation change and at random phases
// of the APVTS callback cycle (flushParameterValuesToValueTree() shortens the
// period to 20 ms while values keep changing). The property
// that distinguishes this design from a fire-and-forget deletion is asserted
// by the next test: the APVTS is already gone when the destructor returns.
TEST_CASE ("APVTS timer is quiesced on the message thread before an off-thread destructor returns", "[processor][threading][lifetime]")
{
    constexpr int numWorkers = 3;
    constexpr int iterationsPerWorker = 120;

    auto* messageManager = juce::MessageManager::getInstance();
    REQUIRE (messageManager->isThisTheMessageThread());

    const auto baselineApvts = SilentiumAudioProcessor::getLiveApvtsCount();

    std::atomic<int> workersFinished { 0 };

    std::vector<std::thread> workers;

    for (int w = 0; w < numWorkers; ++w)
    {
        workers.emplace_back ([&, w]
        {
            for (int i = 0; i < iterationsPerWorker; ++i)
            {
                auto processor = std::make_unique<SilentiumAudioProcessor>();

                // Arm the faster 20 ms re-arm path inside the APVTS callback.
                if (auto* threshold = processor->apvts.getParameter (ParamIDs::threshold))
                    threshold->setValueNotifyingHost (static_cast<float> ((i * 7 + w) % 10) / 10.0f);

                // Sleep 0-24 ms so the destructor lands at different phases
                // of the APVTS timer (100 ms .. 20 ms period).
                std::this_thread::sleep_for (std::chrono::milliseconds ((i * 5 + w * 3) % 25));

                processor.reset();
            }

            workersFinished.fetch_add (1);
        });
    }

    while (workersFinished.load() < numWorkers)
        messageManager->runDispatchLoopUntil (1);

    for (auto& worker : workers)
        worker.join();

    // Nothing may be left behind (a leaked APVTS would also keep a timer alive).
    messageManager->runDispatchLoopUntil (150);
    REQUIRE (SilentiumAudioProcessor::getLiveApvtsCount() == baselineApvts);
}

TEST_CASE ("APVTS is gone by the time an off-thread destructor returns, even before the message thread pumps again", "[processor][threading][lifetime]")
{
    auto* messageManager = juce::MessageManager::getInstance();
    REQUIRE (messageManager->isThisTheMessageThread());

    const auto baselineApvts = SilentiumAudioProcessor::getLiveApvtsCount();

    auto processor = std::make_unique<SilentiumAudioProcessor>();
    REQUIRE (SilentiumAudioProcessor::getLiveApvtsCount() == baselineApvts + 1);

    std::atomic<bool> destroyed { false };
    std::atomic<int> liveRightAfterDestroy { -1 };

    std::thread worker ([&]
    {
        processor.reset();
        liveRightAfterDestroy.store (SilentiumAudioProcessor::getLiveApvtsCount());
        destroyed.store (true);
    });

    while (! destroyed.load())
        messageManager->runDispatchLoopUntil (1);

    worker.join();

    // Observed on the worker itself, before this thread ran anything further.
    REQUIRE (liveRightAfterDestroy.load() == baselineApvts);
}

// The host may block the message thread on the very thread that destroys the
// plugin. The destructor must then give up waiting after
// apvtsRetireTimeoutMs and still complete (degraded mode: it deletes the
// APVTS itself); the queued message must turn into a harmless no-op.
// The message thread is deliberately NOT pumped while the worker destroys.
TEST_CASE ("Off-thread destruction with a stalled message thread is bounded and leaves no stale task", "[processor][threading][lifetime]")
{
    auto* messageManager = juce::MessageManager::getInstance();
    REQUIRE (messageManager->isThisTheMessageThread());

    const auto baselineApvts = SilentiumAudioProcessor::getLiveApvtsCount();
    const auto baselinePollers = SilentiumAudioProcessor::getLiveLatencyPollerCount();

    auto processor = std::make_unique<SilentiumAudioProcessor>();

    std::atomic<bool> destroyed { false };
    const auto start = std::chrono::steady_clock::now();

    std::thread worker ([&]
    {
        processor.reset();
        destroyed.store (true);
    });

    // Not pumping: just wait, with a generous ceiling so a regression to an
    // unbounded wait fails the test instead of hanging the suite.
    const auto ceiling = start + std::chrono::milliseconds (10 * SilentiumAudioProcessor::apvtsRetireTimeoutMs);

    while (! destroyed.load() && std::chrono::steady_clock::now() < ceiling)
        std::this_thread::sleep_for (std::chrono::milliseconds (5));

    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now() - start).count();
    const bool finishedInTime = destroyed.load();

    if (! finishedInTime)
    {
        // Unblock the worker so the thread can be joined before failing.
        while (! destroyed.load())
            messageManager->runDispatchLoopUntil (1);
    }

    worker.join();

    REQUIRE (finishedInTime);
    REQUIRE (elapsedMs >= SilentiumAudioProcessor::apvtsRetireTimeoutMs - 100);
    REQUIRE (SilentiumAudioProcessor::getLiveApvtsCount() == baselineApvts);

    // Now deliver the cancelled task and the retired poller's deletion: both
    // must be harmless (ASan/TSan would trip on a stale delete).
    messageManager->runDispatchLoopUntil (100);
    REQUIRE (SilentiumAudioProcessor::getLiveApvtsCount() == baselineApvts);
    REQUIRE (SilentiumAudioProcessor::getLiveLatencyPollerCount() == baselinePollers);
}
