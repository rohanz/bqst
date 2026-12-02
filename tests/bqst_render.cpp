// Offline render through the real processor (not a CTest): reads a WAV, runs it through
// BqtAudioProcessor with the given parameters, writes a float WAV the same length as the input,
// aligned to it (the reported latency is removed).
//
//   BqstRender <in.wav> <out.wav> [id=value ...] [--render] [--block N] [--preroll SECONDS]
//   BqstRender --list
//   BqstRender --state [id=value ...]
//
// --list prints every parameter; --state prints the state a host would save (after any id=value
// settings), for checking saved-state compatibility.
// Values are plain parameter values (dB, %, 0/1 for switches, index for choices); a choice also
// accepts its label (osRealtime=4x, aSatType=Grit). --render renders as a host export does
// (non-realtime, so osRender selects the oversampling instead of osRealtime). --preroll feeds
// that much silence first (default 0.5 s) so parameter smoothers have settled when the audio
// starts. A mono input is played on both channels. The last stdout line is a JSON summary.
#include "../src/PluginProcessor.h"

#include <juce_audio_formats/juce_audio_formats.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace
{
void listParameters(BqtAudioProcessor& p)
{
    for (auto* parameter : p.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(parameter))
        {
            std::printf("%s (%s) default=%s", ranged->getParameterID().toRawUTF8(), ranged->getName(64).toRawUTF8(),
                        ranged->getCurrentValueAsText().toRawUTF8());
            if (auto* choice = dynamic_cast<juce::AudioParameterChoice*>(ranged))
                std::printf(" choices=%s", choice->choices.joinIntoString("|").toRawUTF8());
            std::printf("\n");
        }
}

bool setParameter(BqtAudioProcessor& p, const juce::String& id, const juce::String& text)
{
    auto* parameter = p.state().getParameter(id);
    if (parameter == nullptr)
    {
        std::fprintf(stderr, "unknown parameter '%s' (use --list)\n", id.toRawUTF8());
        return false;
    }

    float plain = 0.0f;
    const bool numeric = text.containsOnly("0123456789.-+eE") && text.isNotEmpty();
    if (numeric)
        plain = text.getFloatValue();
    else if (auto* choice = dynamic_cast<juce::AudioParameterChoice*>(parameter);
             choice != nullptr && choice->choices.contains(text, true))
        plain = static_cast<float>(choice->choices.indexOf(text, true));
    else
    {
        std::fprintf(stderr, "bad value '%s' for %s\n", text.toRawUTF8(), id.toRawUTF8());
        return false;
    }

    const auto range = parameter->getNormalisableRange();
    if (plain < range.start || plain > range.end)
    {
        std::fprintf(stderr, "%s=%g is outside [%g, %g]\n", id.toRawUTF8(), plain, range.start, range.end);
        return false;
    }

    parameter->setValueNotifyingHost(parameter->convertTo0to1(plain));
    const auto stored = parameter->convertFrom0to1(parameter->getValue());
    if (std::abs(stored - plain) > 1.0e-4f)
        std::fprintf(stderr, "note: %s=%g snapped to %g by the parameter's step\n", id.toRawUTF8(), plain, stored);
    return true;
}
} // namespace

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI juce;

    std::vector<juce::String> positional;
    std::vector<std::pair<juce::String, juce::String>> params;
    bool render = false;
    bool list = false;
    bool state = false;
    int block = 512;
    double prerollSeconds = 0.5;

    for (int i = 1; i < argc; ++i)
    {
        const juce::String arg(argv[i]);
        if (arg == "--render")
            render = true;
        else if (arg == "--list")
            list = true;
        else if (arg == "--state")
            state = true;
        else if (arg == "--block" && i + 1 < argc)
            block = juce::jlimit(16, 8192, juce::String(argv[++i]).getIntValue());
        else if (arg == "--preroll" && i + 1 < argc)
            prerollSeconds = juce::jmax(0.0, juce::String(argv[++i]).getDoubleValue());
        else if (arg.startsWith("--"))
        {
            std::fprintf(stderr, "unknown option %s\n", argv[i]);
            return 2;
        }
        else if (arg.contains("="))
            params.emplace_back(arg.upToFirstOccurrenceOf("=", false, false).trim(),
                                arg.fromFirstOccurrenceOf("=", false, false).trim());
        else
            positional.push_back(arg);
    }

    if (list)
    {
        BqtAudioProcessor processor;
        listParameters(processor);
        return 0;
    }

    if (state)
    {
        // The state a host would save, after any id=value settings (for checking saved-state compatibility).
        BqtAudioProcessor processor;
        for (const auto& [id, value] : params)
            if (! setParameter(processor, id, value))
                return 2;
        juce::MemoryBlock saved;
        processor.getStateInformation(saved);
        auto xml = juce::AudioProcessor::getXmlFromBinary(saved.getData(), static_cast<int>(saved.getSize()));
        std::printf("%s\n", xml != nullptr ? xml->toString().toRawUTF8() : "");
        return xml != nullptr ? 0 : 1;
    }

    if (positional.size() != 2)
    {
        std::fprintf(stderr, "usage: BqstRender <in.wav> <out.wav> [id=value ...] [--render] [--block N] "
                             "[--preroll SECONDS] [--list] [--state]\n");
        return 2;
    }

    const juce::File inFile = juce::File::getCurrentWorkingDirectory().getChildFile(positional[0]);
    const juce::File outFile = juce::File::getCurrentWorkingDirectory().getChildFile(positional[1]);

    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> reader(formats.createReaderFor(inFile));
    if (reader == nullptr)
    {
        std::fprintf(stderr, "cannot read %s\n", inFile.getFullPathName().toRawUTF8());
        return 2;
    }

    const double rate = reader->sampleRate;
    const auto length = static_cast<int>(reader->lengthInSamples);
    const auto inChannels = static_cast<int>(reader->numChannels);
    if (inChannels < 1 || inChannels > 2 || length <= 0)
    {
        std::fprintf(stderr, "need a mono or stereo file with audio (got %d channels, %d samples)\n", inChannels, length);
        return 2;
    }

    juce::AudioBuffer<float> input(2, length);
    reader->read(&input, 0, length, 0, true, true);
    if (inChannels == 1)
        input.copyFrom(1, 0, input, 0, 0, length);

    BqtAudioProcessor processor;
    for (const auto& [id, value] : params)
        if (! setParameter(processor, id, value))
            return 2;

    processor.setNonRealtime(render);
    processor.setPlayConfigDetails(2, 2, rate, block);
    processor.prepareToPlay(rate, block);
    const int latency = processor.getLatencySamples();
    const int preroll = static_cast<int>(std::round(prerollSeconds * rate));

    // Silence pre-roll, then the file, then `latency` samples of silence to flush the delay.
    // Output samples [preroll + latency, preroll + latency + length) line up with the input.
    const int total = preroll + length + latency;
    const int skip = preroll + latency;
    juce::AudioBuffer<float> output(2, length);
    juce::AudioBuffer<float> buffer(2, block);
    juce::MidiBuffer midi;
    bool finite = true;
    int latencyAfter = latency;

    for (int start = 0; start < total; start += block)
    {
        const int n = juce::jmin(block, total - start);
        buffer.setSize(2, n, false, false, true);
        buffer.clear();
        for (int i = 0; i < n; ++i)
        {
            const int source = start + i - preroll;
            if (source >= 0 && source < length)
                for (int ch = 0; ch < 2; ++ch)
                    buffer.setSample(ch, i, input.getSample(ch, source));
        }

        processor.processBlock(buffer, midi);

        for (int i = 0; i < n; ++i)
        {
            const int target = start + i - skip;
            if (target >= 0 && target < length)
                for (int ch = 0; ch < 2; ++ch)
                {
                    const float s = buffer.getSample(ch, i);
                    finite = finite && std::isfinite(s);
                    output.setSample(ch, target, s);
                }
        }
    }

    // Structural settings were fixed before prepareToPlay, so the latency cannot change mid-render;
    // re-read it as a guard.
    latencyAfter = processor.getLatencySamples();
    processor.releaseResources();

    if (! finite)
    {
        std::fprintf(stderr, "non-finite output\n");
        return 1;
    }
    if (latencyAfter != latency)
    {
        std::fprintf(stderr, "latency changed during render (%d -> %d); output misaligned\n", latency, latencyAfter);
        return 1;
    }

    outFile.deleteFile();
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::OutputStream> stream = std::make_unique<juce::FileOutputStream>(outFile);
    if (! static_cast<juce::FileOutputStream*>(stream.get())->openedOk())
    {
        std::fprintf(stderr, "cannot write %s\n", outFile.getFullPathName().toRawUTF8());
        return 2;
    }
    const auto options = juce::AudioFormatWriterOptions {}
                             .withSampleRate(rate)
                             .withNumChannels(2)
                             .withBitsPerSample(32)
                             .withSampleFormat(juce::AudioFormatWriterOptions::SampleFormat::floatingPoint);
    std::unique_ptr<juce::AudioFormatWriter> writer = wav.createWriterFor(stream, options);
    if (writer == nullptr || ! writer->writeFromAudioSampleBuffer(output, 0, length))
    {
        std::fprintf(stderr, "cannot write %s\n", outFile.getFullPathName().toRawUTF8());
        return 2;
    }
    writer.reset();

    // Paths as JSON string literals (quoted and escaped), so any file name parses back unchanged.
    const auto jsonString = [](const juce::String& text) { return juce::JSON::toString(juce::var(text)); };
    std::printf("{\"in\": %s, \"out\": %s, \"rate\": %g, \"samples\": %d, \"latency\": %d, "
                "\"render\": %s, \"preroll\": %d}\n",
                jsonString(inFile.getFullPathName()).toRawUTF8(), jsonString(outFile.getFullPathName()).toRawUTF8(),
                rate, length, latency, render ? "true" : "false", preroll);
    return 0;
}
