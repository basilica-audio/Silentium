// ScopedAllocationGuard counts operator new only; JUCE's HeapBlock uses malloc.
// libmalloc's logger hook sees both, so this test is macOS-only.
#if defined (__APPLE__)

#include "PluginProcessor.h"
#include "dsp/GateEngine.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstdint>
#include <cstdlib>

using MallocLogger = void (std::uint32_t, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uint32_t);
extern "C" MallocLogger* malloc_logger;

namespace
{
    thread_local bool countingAllocations = false;
    thread_local int allocationCount = 0;

    void countAllocation (std::uint32_t type, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uint32_t)
    {
        constexpr std::uint32_t allocationFlag = 2;

        if (countingAllocations && (type & allocationFlag) != 0)
            ++allocationCount;
    }
}

namespace
{
    // Runs `work` with the malloc logger installed and returns how many
    // allocations this thread made inside it.
    template <typename Work>
    int countAllocationsIn (Work&& work)
    {
        auto* const previousLogger = malloc_logger;
        malloc_logger = countAllocation;
        allocationCount = 0;
        countingAllocations = true;

        work();

        countingAllocations = false;
        malloc_logger = previousLogger;
        return allocationCount;
    }

    void enableEveryDetectorPath (GateEngine& engine)
    {
        engine.setScSlope24 (true);
        engine.setDetectorMode (true);
        engine.setSmoothOpen (true);
    }
}

// Without this, a hook that silently sees nothing would make every check below
// pass. AddressSanitizer brings its own allocator, which does not call
// libmalloc's logger, so the self-check cannot hold in the sanitizer build.
#if defined (__has_feature)
 #if __has_feature (address_sanitizer)
  #define SILENTIUM_TEST_HAS_ASAN 1
 #endif
#endif

#ifndef SILENTIUM_TEST_HAS_ASAN
TEST_CASE ("The malloc hook sees a plain malloc", "[realtime]")
{
    void* volatile memory = nullptr;

    const auto count = countAllocationsIn ([&] { memory = std::malloc (64); });
    std::free (memory);

    CHECK (count > 0);
}
#endif

TEST_CASE ("The first block after prepare() does not allocate", "[realtime]")
{
    const auto numChannels = GENERATE (1, 2);
    const auto featuresOnBeforePrepare = GENERATE (false, true);
    const auto featuresOnAfterPrepare = GENERATE (false, true);
    CAPTURE (numChannels, featuresOnBeforePrepare, featuresOnAfterPrepare);

    GateEngine engine;

    if (featuresOnBeforePrepare)
        enableEveryDetectorPath (engine);

    engine.prepare ({ 48000.0, 512, static_cast<juce::uint32> (numChannels) });

    if (featuresOnAfterPrepare)
        enableEveryDetectorPath (engine);

    juce::AudioBuffer<float> buffer (numChannels, 512);
    buffer.clear();
    juce::dsp::AudioBlock<float> block (buffer);

    CHECK (countAllocationsIn ([&] { engine.process (block); }) == 0);

    engine.reset();

    CHECK (countAllocationsIn ([&] { engine.process (block); }) == 0);
}

TEST_CASE ("The first processBlock after prepareToPlay() does not allocate", "[realtime]")
{
    SilentiumAudioProcessor processor;
    processor.prepareToPlay (48000.0, 512);

    juce::AudioBuffer<float> buffer (2, 512);
    buffer.clear();
    juce::MidiBuffer midi;

    CHECK (countAllocationsIn ([&] { processor.processBlock (buffer, midi); }) == 0);
}

#endif
