// ScopedAllocationGuard counts operator new only; JUCE's HeapBlock uses malloc.
// libmalloc's logger hook sees both, so this test is macOS-only.
#if defined (__APPLE__)

#include "dsp/GateEngine.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>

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

TEST_CASE ("The first block after prepare() does not allocate", "[realtime]")
{
    GateEngine engine;
    engine.prepare ({ 48000.0, 512, 2 });

    juce::AudioBuffer<float> buffer (2, 512);
    buffer.clear();
    juce::dsp::AudioBlock<float> block (buffer);

    auto* const previousLogger = malloc_logger;
    malloc_logger = countAllocation;
    allocationCount = 0;
    countingAllocations = true;

    engine.process (block);

    countingAllocations = false;
    malloc_logger = previousLogger;

    CHECK (allocationCount == 0);
}

#endif
