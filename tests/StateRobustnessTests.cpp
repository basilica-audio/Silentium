// SILENTIUM-05: the state chunk comes from outside the plugin.
#include "PluginProcessor.h"
#include "TestHelpers.h"
#include "params/ParameterIds.h"

#include <catch2/catch_test_macros.hpp>

namespace
{
    void loadXml (SilentiumAudioProcessor& processor, const juce::XmlElement& xml)
    {
        juce::MemoryBlock data;
        juce::AudioProcessor::copyXmlToBinary (xml, data);
        processor.setStateInformation (data.getData(), static_cast<int> (data.getSize()));
    }

    void checkStillUsable (SilentiumAudioProcessor& processor)
    {
        for (auto* parameter : processor.getParameters())
        {
            const auto value = parameter->getValue();
            CHECK (std::isfinite (value));
            CHECK (value >= 0.0f);
            CHECK (value <= 1.0f);
        }

        processor.prepareToPlay (48000.0, 512);

        juce::AudioBuffer<float> buffer (2, 512);
        TestHelpers::fillWithSine (buffer, 48000.0, 1000.0, 0.5f);
        juce::MidiBuffer midi;
        processor.processBlock (buffer, midi);

        CHECK (TestHelpers::allSamplesFinite (buffer));
    }
}

TEST_CASE ("Malformed state blobs are ignored", "[state][robustness]")
{
    SilentiumAudioProcessor processor;
    juce::MemoryBlock valid;
    processor.getStateInformation (valid);

    processor.setStateInformation (nullptr, 0);
    processor.setStateInformation (valid.getData(), -1);
    processor.setStateInformation (valid.getData(), 4);
    processor.setStateInformation (valid.getData(), static_cast<int> (valid.getSize() / 2));

    const char garbage[] = "this is not a state chunk";
    processor.setStateInformation (garbage, static_cast<int> (sizeof (garbage)));

    loadXml (processor, juce::XmlElement ("SOMETHING_ELSE"));

    checkStillUsable (processor);
}

TEST_CASE ("Hostile state XML leaves the parameters finite and in range", "[state][robustness]")
{
    SilentiumAudioProcessor processor;
    const auto rootTag = processor.apvts.state.getType().toString();

    SECTION ("non-finite, huge and non-numeric parameter values")
    {
        for (const auto* text : { "nan", "inf", "-inf", "1e999", "1e30", "-1e30", "abc", "" })
        {
            INFO ("value=\"" << text << "\"");
            juce::XmlElement xml (rootTag);

            for (auto* parameter : processor.getParameters())
            {
                auto* withId = dynamic_cast<juce::AudioProcessorParameterWithID*> (parameter);
                REQUIRE (withId != nullptr);
                auto* child = xml.createNewChildElement ("PARAM");
                child->setAttribute ("id", withId->paramID);
                child->setAttribute ("value", text);
            }

            loadXml (processor, xml);
            checkStillUsable (processor);

            for (const auto* id : { ParamIDs::threshold, ParamIDs::range })
                CHECK (std::isfinite (processor.apvts.getRawParameterValue (id)->load()));
        }
    }

    SECTION ("non-numeric stateVersion and deep nesting")
    {
        juce::XmlElement xml (rootTag);
        xml.setAttribute (SilentiumAudioProcessor::stateVersionAttribute, "banana");

        auto* node = &xml;

        for (int depth = 0; depth < 2000; ++depth)
            node = node->createNewChildElement ("NESTED");

        loadXml (processor, xml);
        checkStillUsable (processor);
    }
}
