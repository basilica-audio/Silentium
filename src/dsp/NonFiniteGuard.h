#pragma once

// Canonical copy for the Basilica Audio suite. Copy this file verbatim to
// src/dsp/NonFiniteGuard.h in each plugin; do not edit it per repo. It moves
// to basilica-common once every plugin ships the identical file.

#include <juce_audio_basics/juce_audio_basics.h>

#include <bit>
#include <cstdint>

namespace basilica
{
/** True if the value is neither NaN nor infinite. Tests the exponent bits, so
    the result holds under -ffast-math, where std::isfinite may be folded to true. */
inline bool isFiniteSample (float value) noexcept
{
    return (std::bit_cast<std::uint32_t> (value) & 0x7f800000u) != 0x7f800000u;
}

inline bool isFiniteSample (double value) noexcept
{
    return (std::bit_cast<std::uint64_t> (value) & 0x7ff0000000000000ull) != 0x7ff0000000000000ull;
}

/** Replaces every NaN and infinite sample in [startSample, startSample + numSamples)
    of every channel with zero. Finite samples are left bit-identical.
    Returns true if at least one sample was replaced. No allocation, no locks. */
template <typename SampleType>
bool scrubNonFinite (juce::AudioBuffer<SampleType>& buffer, int startSample, int numSamples) noexcept
{
    bool replaced = false;

    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
    {
        auto* samples = buffer.getWritePointer (channel, startSample);

        for (int i = 0; i < numSamples; ++i)
        {
            if (! isFiniteSample (samples[i]))
            {
                samples[i] = SampleType (0);
                replaced = true;
            }
        }
    }

    return replaced;
}

template <typename SampleType>
bool scrubNonFinite (juce::AudioBuffer<SampleType>& buffer) noexcept
{
    return scrubNonFinite (buffer, 0, buffer.getNumSamples());
}

/** True if every sample in [startSample, startSample + numSamples) of every channel is finite. */
template <typename SampleType>
bool allSamplesFinite (const juce::AudioBuffer<SampleType>& buffer, int startSample, int numSamples) noexcept
{
    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
    {
        const auto* samples = buffer.getReadPointer (channel, startSample);

        for (int i = 0; i < numSamples; ++i)
            if (! isFiniteSample (samples[i]))
                return false;
    }

    return true;
}

template <typename SampleType>
bool allSamplesFinite (const juce::AudioBuffer<SampleType>& buffer) noexcept
{
    return allSamplesFinite (buffer, 0, buffer.getNumSamples());
}
} // namespace basilica
