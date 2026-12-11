// Issue #57: one non-finite sample used to latch in the detector filters and
// keep the gate closed until reset(). Nothing here calls reset() after the
// poisoned block - recovery has to happen on its own.
#include "PluginProcessor.h"
#include "TestHelpers.h"
#include "params/ParameterIds.h"

#include <catch2/catch_test_macros.hpp>

#include <limits>

namespace
{
    constexpr double sampleRate = 48000.0;
    constexpr int blockSize = 512;
    constexpr float amplitude = 0.5f;

    void setParam (SilentiumAudioProcessor& processor, const char* id, float realValue)
    {
        auto* param = processor.apvts.getParameter (id);
        REQUIRE (param != nullptr);
        param->setValueNotifyingHost (param->convertTo0to1 (realValue));
    }

    // Channels 0/1 are the main bus, 2/3 (if present) the sidechain.
    void run (SilentiumAudioProcessor& processor, juce::AudioBuffer<float>& buffer, juce::int64& sampleIndex)
    {
        TestHelpers::fillWithSine (buffer, sampleRate, 1000.0, amplitude, sampleIndex);
        sampleIndex += buffer.getNumSamples();
        juce::MidiBuffer midi;
        processor.processBlock (buffer, midi);
    }

    float mainPeak (const juce::AudioBuffer<float>& buffer)
    {
        return std::max (buffer.getMagnitude (0, 0, buffer.getNumSamples()),
                         buffer.getMagnitude (1, 0, buffer.getNumSamples()));
    }

    void checkRecovery (bool useSidechain, int poisonedChannel, float poison, bool listen, bool steepSlope)
    {
        SilentiumAudioProcessor processor;

        if (useSidechain)
        {
            auto layout = processor.getBusesLayout();
            layout.inputBuses.getReference (1) = juce::AudioChannelSet::stereo();
            REQUIRE (processor.setBusesLayout (layout));
        }

        processor.prepareToPlay (sampleRate, blockSize);
        setParam (processor, ParamIDs::threshold, -40.0f);
        setParam (processor, ParamIDs::listen, listen ? 1.0f : 0.0f);
        setParam (processor, ParamIDs::scSlope, static_cast<float> (steepSlope ? ParamConstants::scSlope24
                                                                              : ParamConstants::scSlope12));

        juce::AudioBuffer<float> buffer (useSidechain ? 4 : 2, blockSize);
        juce::int64 sampleIndex = 0;

        for (int i = 0; i < 8; ++i)
            run (processor, buffer, sampleIndex);

        REQUIRE (mainPeak (buffer) > 0.1f);

        TestHelpers::fillWithSine (buffer, sampleRate, 1000.0, amplitude, sampleIndex);
        sampleIndex += blockSize;
        buffer.setSample (poisonedChannel, 100, poison);

        juce::MidiBuffer midi;
        processor.processBlock (buffer, midi);

        for (int channel = 0; channel < 2; ++channel)
            for (int sample = 0; sample < blockSize; ++sample)
                REQUIRE (std::isfinite (buffer.getSample (channel, sample)));

        CHECK (std::isfinite (processor.getInputLevelDb()));

        for (int i = 0; i < 8; ++i)
        {
            run (processor, buffer, sampleIndex);

            for (int sample = 0; sample < blockSize; ++sample)
                REQUIRE (std::isfinite (buffer.getSample (0, sample)));
        }

        // The gate opens again (in Listen mode: the detector signal is back).
        CHECK (mainPeak (buffer) > 0.1f);
    }
}

TEST_CASE ("One non-finite sample does not latch the detector", "[robustness][nan]")
{
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    const auto inf = std::numeric_limits<float>::infinity();

    for (const auto poison : { nan, inf, -inf })
        for (const auto listen : { false, true })
            for (const auto steepSlope : { false, true })
            {
                INFO ("poison " << poison << ", listen " << listen << ", 24 dB/oct " << steepSlope);

                SECTION ("main input")
                {
                    checkRecovery (false, 0, poison, listen, steepSlope);
                }

                SECTION ("external sidechain")
                {
                    checkRecovery (true, 2, poison, listen, steepSlope);
                }
            }
}

TEST_CASE ("Detector filters overflowing on huge finite input recover without reset()", "[robustness][nan]")
{
    SilentiumAudioProcessor processor;
    processor.prepareToPlay (sampleRate, blockSize);
    setParam (processor, ParamIDs::threshold, -40.0f);

    juce::AudioBuffer<float> buffer (2, blockSize);
    juce::MidiBuffer midi;
    juce::int64 sampleIndex = 0;

    // Alternating full-range floats overflow the sidechain high-pass.
    for (int channel = 0; channel < 2; ++channel)
        for (int sample = 0; sample < blockSize; ++sample)
            buffer.setSample (channel, sample, (sample % 2 == 0 ? 1.0f : -1.0f) * std::numeric_limits<float>::max());

    processor.processBlock (buffer, midi);
    CHECK (TestHelpers::allSamplesFinite (buffer));

    for (int i = 0; i < 8; ++i)
        run (processor, buffer, sampleIndex);

    CHECK (TestHelpers::allSamplesFinite (buffer));
    CHECK (mainPeak (buffer) > 0.1f);
}
