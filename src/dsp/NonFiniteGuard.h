#pragma once

#include <juce_dsp/juce_dsp.h>

#include <cmath>
#include <cstddef>

// A single NaN or Inf that reaches a recursive filter or envelope stays there
// until reset(). Replace non-finite samples with silence before they get that
// far. Finite samples are never modified. Allocation-free.
namespace NonFiniteGuard
{
    inline void sanitise (juce::dsp::AudioBlock<float> block) noexcept
    {
        for (size_t channel = 0; channel < block.getNumChannels(); ++channel)
        {
            auto* data = block.getChannelPointer (channel);

            for (size_t sample = 0; sample < block.getNumSamples(); ++sample)
                if (! std::isfinite (data[sample]))
                    data[sample] = 0.0f;
        }
    }
}
