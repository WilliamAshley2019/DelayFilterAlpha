// === File: PluginProcessor.cpp ===
#include "PluginProcessor.h"
#include "PluginEditor.h"

DelayFilterPluginAudioProcessor::DelayFilterPluginAudioProcessor()
    : AudioProcessor(BusesProperties().withInput("Input", juce::AudioChannelSet::stereo(), true)
        .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
    apvts(*this, nullptr, "Parameters", createParameters())
{
}

DelayFilterPluginAudioProcessor::~DelayFilterPluginAudioProcessor() = default;

juce::AudioProcessorValueTreeState::ParameterLayout DelayFilterPluginAudioProcessor::createParameters()
{
    std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

    // Global
    params.push_back(std::make_unique<juce::AudioParameterChoice>("filterType", "Filter Type",
        juce::StringArray{ "Comb", "FIR", "IIR", "Phaser", "Flanger" }, 0));

    params.push_back(std::make_unique<juce::AudioParameterFloat>("mix", "Mix", juce::NormalisableRange<float>(0.0f, 1.0f), 0.5f));

    // Delay / comb / flanger
    params.push_back(std::make_unique<juce::AudioParameterFloat>("delayMs", "Delay (ms)", juce::NormalisableRange<float>(0.1f, 1000.0f), 20.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("feedback", "Feedback", juce::NormalisableRange<float>(-0.99f, 0.99f), 0.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("taps", "Taps", juce::NormalisableRange<float>(1.0f, 16.0f, 1.0f), 2.0f));

    // FIR specific: windowed gain control for taps (single master for simplicity)
    params.push_back(std::make_unique<juce::AudioParameterFloat>("tapGain", "Tap Gain", juce::NormalisableRange<float>(0.0f, 1.0f), 0.5f));

    // IIR simple biquad control
    params.push_back(std::make_unique<juce::AudioParameterFloat>("iirFreq", "IIR Freq", juce::NormalisableRange<float>(20.0f, 20000.0f), 1000.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("iirQ", "IIR Q", juce::NormalisableRange<float>(0.1f, 20.0f), 0.707f));

    // Phaser / flanger LFO
    params.push_back(std::make_unique<juce::AudioParameterFloat>("lfoRate", "LFO Rate Hz", juce::NormalisableRange<float>(0.01f, 10.0f), 0.5f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>("lfoDepth", "LFO Depth ms", juce::NormalisableRange<float>(0.0f, 10.0f), 2.0f));

    return { params.begin(), params.end() };
}

void DelayFilterPluginAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    (void)samplesPerBlock;
    currentSampleRate = sampleRate;
    int maxDelaySamples = static_cast<int>(sampleRate * 2.0); // 2 seconds max
    delayBuffer.setSize(2, maxDelaySamples);
    delayBuffer.clear();
    writePosition = 0;
    lfoPhase = 0.0;

    std::fill(std::begin(xz1), std::end(xz1), 0.0f);
    std::fill(std::begin(xz2), std::end(xz2), 0.0f);
    std::fill(std::begin(yz1), std::end(yz1), 0.0f);
    std::fill(std::begin(yz2), std::end(yz2), 0.0f);
    std::fill(std::begin(ap_x1), std::end(ap_x1), 0.0f);
    std::fill(std::begin(ap_y1), std::end(ap_y1), 0.0f);
    std::fill(std::begin(ap_x2), std::end(ap_x2), 0.0f);
    std::fill(std::begin(ap_y2), std::end(ap_y2), 0.0f);
}

void DelayFilterPluginAudioProcessor::releaseResources() {}

bool DelayFilterPluginAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    if (layouts.getMainInputChannelSet() != juce::AudioChannelSet::stereo()) return false;
    if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo()) return false;
    return true;
}

void DelayFilterPluginAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    auto totalNumInputChannels = getTotalNumInputChannels();
    auto totalNumOutputChannels = getTotalNumOutputChannels();

    for (auto i = totalNumInputChannels; i < totalNumOutputChannels; ++i)
        buffer.clear(i, 0, buffer.getNumSamples());

    // Read parameter values (atomic-safe snapshot)
    int filterType = static_cast<int>(*apvts.getRawParameterValue("filterType"));
    float mix = *apvts.getRawParameterValue("mix");
    float delayMs = *apvts.getRawParameterValue("delayMs");
    float feedback = *apvts.getRawParameterValue("feedback");
    int taps = static_cast<int>(*apvts.getRawParameterValue("taps"));
    float tapGain = *apvts.getRawParameterValue("tapGain");
    float iirFreq = *apvts.getRawParameterValue("iirFreq");
    float iirQ = *apvts.getRawParameterValue("iirQ");
    float lfoRate = *apvts.getRawParameterValue("lfoRate");
    float lfoDepthMs = *apvts.getRawParameterValue("lfoDepth");

    const int numSamples = buffer.getNumSamples();
    const int maxDelaySamples = delayBuffer.getNumSamples();
    const int numCh = 2;

    // Compute IIR coefficients if needed
    if (filterType == 2)
    {
        double omega = 2.0 * juce::MathConstants<double>::pi * static_cast<double>(iirFreq) / currentSampleRate;
        double sn = std::sin(omega);
        double cs = std::cos(omega);
        double alpha = sn / (2.0 * static_cast<double>(iirQ));
        float a0 = 1.0f + static_cast<float>(alpha);
        iir_b0 = static_cast<float>((1.0 - cs) / 2.0 / a0);
        iir_b1 = 2.0f * iir_b0;
        iir_b2 = iir_b0;
        iir_a1 = static_cast<float>(-2.0 * cs / a0);
        iir_a2 = static_cast<float>((1.0 - alpha) / a0);
    }

    // Cache pointers
    std::vector<float*> channelPtrs(numCh);
    std::vector<float*> delayPtrs(numCh);
    for (int ch = 0; ch < numCh; ++ch)
    {
        channelPtrs[ch] = buffer.getWritePointer(ch);
        delayPtrs[ch] = delayBuffer.getWritePointer(ch);
    }

    // LFO setup
    double currentLfoPhase = lfoPhase;
    double lfoIncrement = 2.0 * juce::MathConstants<double>::pi * lfoRate / currentSampleRate;

    // Process per sample, synced across channels
    int currentWritePos = writePosition;
    for (int i = 0; i < numSamples; ++i)
    {
        // Compute LFO
        double lfoValD = std::sin(currentLfoPhase);
        currentLfoPhase += lfoIncrement;
        if (currentLfoPhase >= 2.0 * juce::MathConstants<double>::pi)
            currentLfoPhase -= 2.0 * juce::MathConstants<double>::pi;
        float lfoVal = static_cast<float>(lfoValD);
        float modMs = lfoDepthMs * lfoVal;

        // Read inputs for this sample
        float ins[2];
        for (int ch = 0; ch < numCh; ++ch)
            ins[ch] = channelPtrs[ch][i];

        // Process each channel
        float wets[2];
        float toWrites[2];
        for (int ch = 0; ch < numCh; ++ch)
        {
            float in = ins[ch];
            float wet = in;

            int ds = 0;
            switch (filterType)
            {
            case 0: // Comb: feedforward single tap with feedback
            {
                float delaySamplesF = delayMs * 0.001f * static_cast<float>(currentSampleRate);
                ds = static_cast<int>(juce::jlimit(1.0f, static_cast<float>(maxDelaySamples - 1), delaySamplesF));
                int readIndex = (currentWritePos - ds + maxDelaySamples) % maxDelaySamples;
                float delayed = delayPtrs[ch][readIndex];
                wet = in + feedback * delayed;
                toWrites[ch] = wet;
                break;
            }
            case 1: // FIR: multi-tap feedforward
            {
                wet = 0.0f;
                if (taps < 1) taps = 1;
                float gainPerTap = tapGain / static_cast<float>(taps);
                wet += in * gainPerTap; // tap 0
                float totalSpanMs = delayMs;
                for (int t = 1; t < taps; ++t)
                {
                    float frac = static_cast<float>(t) / static_cast<float>(taps - 1);
                    float tapDms = frac * totalSpanMs;
                    float tapDsF = tapDms * 0.001f * static_cast<float>(currentSampleRate);
                    int tapDs = static_cast<int>(juce::jlimit(0.0f, static_cast<float>(maxDelaySamples - 1), tapDsF));
                    int tapIndex = (currentWritePos - tapDs + maxDelaySamples) % maxDelaySamples;
                    float tapVal = delayPtrs[ch][tapIndex];
                    wet += tapVal * gainPerTap;
                }
                toWrites[ch] = in;
                break;
            }
            case 2: // IIR: biquad lowpass
            {
                float xn1 = xz1[ch];
                float xn2 = xz2[ch];
                float yn1 = yz1[ch];
                float yn2 = yz2[ch];
                float tempOut = iir_b0 * in + iir_b1 * xn1 + iir_b2 * xn2 - iir_a1 * yn1 - iir_a2 * yn2;
                wet = tempOut;
                xz2[ch] = xn1;
                xz1[ch] = in;
                yz2[ch] = yn1;
                yz1[ch] = tempOut;
                toWrites[ch] = in;
                break;
            }
            case 3: // Phaser: 2 allpass stages
            {
                float a = 0.5f + 0.5f * lfoVal;
                // Stage 1
                float out1 = ap_x1[ch] + a * (in - ap_y1[ch]);
                // Stage 2
                float out2 = ap_x2[ch] + a * (out1 - ap_y2[ch]);
                wet = in * (1.0f - std::abs(feedback)) + feedback * out2; // use feedback as depth
                // Update states
                ap_y1[ch] = out1;
                ap_x1[ch] = in;
                ap_y2[ch] = out2;
                ap_x2[ch] = out1;
                toWrites[ch] = in;
                break;
            }
            case 4: // Flanger: modulated feedback comb
            {
                float modDelayMs = delayMs + modMs;
                float delaySamplesF = juce::jlimit(0.1f, 1000.0f, modDelayMs) * 0.001f * static_cast<float>(currentSampleRate);
                ds = static_cast<int>(juce::jlimit(1.0f, static_cast<float>(maxDelaySamples - 1), delaySamplesF));
                int readIndex = (currentWritePos - ds + maxDelaySamples) % maxDelaySamples;
                float delayed = delayPtrs[ch][readIndex];
                wet = in + feedback * delayed;
                toWrites[ch] = wet;
                break;
            }
            default:
                wet = in;
                toWrites[ch] = in;
            }
            wets[ch] = wet;

            // Apply mix
            float outSample = in * (1.0f - mix) + wet * mix;
            channelPtrs[ch][i] = outSample;
        }

        // Write to delay buffer for this sample (only for delay-based filters)
        bool writeDelay = (filterType == 0 || filterType == 1 || filterType == 4);
        if (writeDelay)
        {
            for (int ch = 0; ch < numCh; ++ch)
            {
                delayPtrs[ch][currentWritePos] = toWrites[ch];
            }
        }

        // Advance write position
        currentWritePos = (currentWritePos + 1) % maxDelaySamples;
    }

    // Update LFO phase and write position
    lfoPhase = currentLfoPhase;
    writePosition = currentWritePos;
}

void DelayFilterPluginAudioProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();
    if (state.isValid())
    {
        if (auto xml = state.createXml())
        {
            copyXmlToBinary(*xml, destData);
        }
    }
}

void DelayFilterPluginAudioProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    std::unique_ptr<juce::XmlElement> xmlState(getXmlFromBinary(data, sizeInBytes));
    if (xmlState != nullptr)
    {
        juce::ValueTree tree(juce::ValueTree::fromXml(*xmlState));
        if (tree.isValid() && tree.getType() == apvts.state.getType())
            apvts.replaceState(std::move(tree));
    }
}

void DelayFilterPluginAudioProcessor::setCurrentProgram(int index)
{
    (void)index;
}

const juce::String DelayFilterPluginAudioProcessor::getProgramName(int index)
{
    (void)index;
    return {};
}

void DelayFilterPluginAudioProcessor::changeProgramName(int index, const juce::String& newName)
{
    (void)index;
    (void)newName;
}

juce::AudioProcessorEditor* DelayFilterPluginAudioProcessor::createEditor()
{
    return new DelayFilterPluginAudioProcessorEditor(*this);
}

// This creates new instances of the plugin
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new DelayFilterPluginAudioProcessor();
}