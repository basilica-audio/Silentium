// SILENTIUM-02: the bypassed signal must arrive as late as the reported latency.
#include "PluginProcessor.h"
#include "params/ParameterIds.h"

#include <catch2/catch_test_macros.hpp>

namespace
{
    constexpr double sampleRate = 48000.0;
    constexpr int blockSize = 512;

    // Returns the position of the impulse in a bypassed block, or -1.
    int bypassedImpulsePosition (SilentiumAudioProcessor& processor)
    {
        juce::AudioBuffer<float> buffer (2, 2048);
        juce::MidiBuffer midi;
        buffer.clear();
        buffer.setSample (0, 0, 0.5f);
        buffer.setSample (1, 0, 0.5f);
        processor.processBlockBypassed (buffer, midi);

        for (int i = 0; i < buffer.getNumSamples(); ++i)
            if (buffer.getSample (0, i) != 0.0f)
            {
                // Unity gain: no gating in bypass.
                CHECK (buffer.getSample (0, i) == 0.5f);
                return i;
            }

        return -1;
    }
}

TEST_CASE ("Bypassed audio is delayed by the reported latency", "[latency][bypass]")
{
    SilentiumAudioProcessor processor;
    processor.prepareToPlay (sampleRate, blockSize);

    REQUIRE (processor.getLatencySamples() == 240);
    CHECK (bypassedImpulsePosition (processor) == 240);

    SECTION ("and follows a live Lookahead change")
    {
        auto* lookahead = processor.apvts.getParameter (ParamIDs::lookahead);
        REQUIRE (lookahead != nullptr);
        lookahead->setValueNotifyingHost (lookahead->convertTo0to1 (10.0f));

        // Let the tap crossfade finish and the old impulse drain.
        juce::AudioBuffer<float> silence (2, 2048);
        juce::MidiBuffer midi;
        silence.clear();
        processor.processBlockBypassed (silence, midi);

        CHECK (bypassedImpulsePosition (processor) == 480);
    }
}

TEST_CASE ("Leaving bypass replays no audio from before it", "[latency][bypass]")
{
    SilentiumAudioProcessor processor;
    processor.prepareToPlay (sampleRate, blockSize);

    auto* range = processor.apvts.getParameter (ParamIDs::range);
    REQUIRE (range != nullptr);
    range->setValueNotifyingHost (range->convertTo0to1 (0.0f)); // gate never attenuates

    juce::AudioBuffer<float> buffer (2, blockSize);
    juce::MidiBuffer midi;

    for (int channel = 0; channel < 2; ++channel)
        juce::FloatVectorOperations::fill (buffer.getWritePointer (channel), 0.5f, blockSize);

    processor.processBlock (buffer, midi);

    // A long bypassed stretch of silence...
    for (int i = 0; i < 4; ++i)
    {
        buffer.clear();
        processor.processBlockBypassed (buffer, midi);
    }

    // ...must have flushed the audio that was in the delay line before it.
    buffer.clear();
    processor.processBlock (buffer, midi);
    CHECK (buffer.getMagnitude (0, blockSize) == 0.0f);
}
