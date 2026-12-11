#include "PluginProcessor.h"
#include "Presets.h"

namespace
{
    // Lock-free "max since last read" so short peaks aren't missed between UI frames.
    void updatePeak (std::atomic<float>& peak, float value) noexcept
    {
        auto current = peak.load (std::memory_order_relaxed);
        while (value > current && ! peak.compare_exchange_weak (current, value, std::memory_order_relaxed)) {}
    }
}

//==============================================================================
PluginProcessor::PluginProcessor()
    : PluginProcessor (juce::AudioProcessorValueTreeState::ParameterLayout{})
{
}

PluginProcessor::PluginProcessor (juce::AudioProcessorValueTreeState::ParameterLayout layout)
    : AudioProcessor (BusesProperties()
                          // In the app, every input of the audio interface (up to maxAppInputs):
                          // DAW tracks each pick theirs. Live mode uses the first.
                          .withInput  ("Input",  juce::JUCEApplicationBase::isStandaloneApp()
                                                     ? juce::AudioChannelSet::discreteChannels (maxAppInputs)
                                                     : juce::AudioChannelSet::mono(),   true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      params (layout),
      state (*this, nullptr, "MicFX", std::move (layout)),
      pitchModule (*chain.find<fx::modules::Pitch>()),
      autoLevelModule (*chain.find<fx::modules::AutoLevel>()),
      vocoderModule (chain.find<fx::modules::VocoderModule>())
{
    using Kind = Binding::Kind;

    for (int m = 0; m < chain.size(); ++m)
    {
        auto& module = chain[m];

        for (int v = 0; v < module.getNumValues(); ++v)
        {
            auto* parameter = state.getParameter (module.getValueId (v));
            jassert (parameter != nullptr); // every module value must have a plugin parameter

            if (parameter == nullptr)
                continue;

            const auto kind = dynamic_cast<juce::AudioParameterBool*> (parameter) != nullptr   ? Kind::toggle
                            : dynamic_cast<juce::AudioParameterChoice*> (parameter) != nullptr ? Kind::choice
                                                                                               : Kind::number;
            bindings.push_back ({ &module.getValue (v), parameter, kind });
        }
    }

    liveMacros = std::make_unique<LiveMacros> (bindings.size());
    for (int m = 0; m < LiveMacros::numMacros; ++m)
        macroParams[(size_t) m] = dynamic_cast<juce::AudioParameterFloat*> (state.getParameter ("macro" + juce::String (m + 1)));

    liveHistory.getPreset = [this] { return currentPreset.load(); };
    liveHistory.setPreset = [this] (int index) { currentPreset = index; };

    // MIDI learn's own actions: step through the factory presets, the panic mute.
    midiMap.onPresetStep = [this] (int delta)
    {
        const auto count = getNumPrograms();
        if (count > 0)
            setCurrentProgram (((currentPreset.load() + delta) % count + count) % count);
    };
    // Each setlist song keeps the order of its effects with its sound.
    setlist.getChainOrder = [this] { return getChainOrder().joinIntoString (","); };
    setlist.setChainOrder = [this] (const juce::String& keys) { setChainOrder (juce::StringArray::fromTokens (keys, ",", "")); };

    midiMap.onMuteToggle = [this] { outputMuted = ! outputMuted.load(); };
    midiMap.onScene = [this] (const juce::String& action)
    {
        if (action == "scene.next")          scenes.step (1);
        else if (action == "scene.previous") scenes.step (-1);
        else                                 scenes.recall (action.fromFirstOccurrenceOf ("scene.", false, false).getIntValue() - 1);
    };

    // Saves and backups keep the instruments' current settings (plugin knobs, sounds).
    dawProject.onBeforeWrite = [this] { dawEngine.captureInstrumentStates(); };

    startTimerHz (5);
}

void PluginProcessor::updateLatency()
{
    const auto latency = dawMode.load() ? dawEngine.getLatencySamples() : chain.getLatencySamples();

    if (latency != getLatencySamples())
        setLatencySamples (latency);
}

//==============================================================================
bool PluginProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto in  = layouts.getMainInputChannelSet();
    const auto out = layouts.getMainOutputChannelSet();

    const auto isMonoOrStereo = [] (const juce::AudioChannelSet& set)
    {
        return set == juce::AudioChannelSet::mono() || set == juce::AudioChannelSet::stereo();
    };

    // The app takes any number of inputs (as many as the interface has open).
    if (juce::JUCEApplicationBase::isStandaloneApp())
        return in.size() <= maxAppInputs && isMonoOrStereo (out);

    return isMonoOrStereo (in) && isMonoOrStereo (out) && in.size() <= out.size();
}

void PluginProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    const juce::dsp::ProcessSpec spec { sampleRate,
                                        (juce::uint32) samplesPerBlock,
                                        (juce::uint32) juce::jmax (1, getTotalNumOutputChannels()) };

    inputGain.prepare (spec);
    outputGain.prepare (spec);
    limiter.prepare (spec);

    inputGain.setRampDurationSeconds (0.05);
    outputGain.setRampDurationSeconds (0.05);

    // Brick-wall-ish protection for your ears (and your listeners').
    limiter.setThreshold (-1.0f);
    limiter.setRelease (100.0f);

    updateDspParameters();
    chain.prepare (spec); // starts every module from its current values

    recorder.prepare (sampleRate, (int) spec.numChannels);
    computerAudio.prepare (sampleRate, samplesPerBlock);
    liveInstruments.prepare (sampleRate, samplesPerBlock);
    removeMappedMidi = [this] (juce::MidiBuffer& notes) { midiMap.removeMapped (notes); };
    instrumentBuffer.setSize (2, juce::jmax (samplesPerBlock, 4096));
    computerMonitor.setSize (2, juce::jmax (samplesPerBlock, 4096));
    computerRecord.setSize (2, juce::jmax (samplesPerBlock, 4096));
    recordMix.setSize (2, juce::jmax (samplesPerBlock, 4096));
    liveCapture.configure (sampleRate, 3, captureSeconds.load());
    multitrack.prepare (sampleRate);
    looper.prepare (sampleRate);
    pitchTap.prepare (sampleRate);
    soundCheck.prepare (sampleRate);
    loopInput.setSize (2, juce::jmax (samplesPerBlock, 4096));
    loopInput.clear();
    backingBuffer.setSize (juce::jmax (2, getTotalNumOutputChannels()), juce::jmax (samplesPerBlock, 4096));
    backingMeter.prepare (sampleRate);
    backingWasPlaying = false;
    dawEngine.setClockSender (&midiClock.sender);
    dawEngine.prepare (sampleRate, samplesPerBlock);
    chordFollower.prepare (sampleRate);
    mixGuardGain = 1.0f;
    mixGuardRelease = 1.0f - std::exp (-1.0f / (0.1f * (float) sampleRate)); // ~100 ms
    // Room for blocks a bit larger than announced; hosts occasionally send them.
    dryInput.setSize (1, juce::jmax (samplesPerBlock, 4096));
    dryInput.clear();

    // Start from the current values instead of ramping from the defaults.
    inputGain.reset();
    outputGain.reset();
    limiter.reset();

    updateLatency();
}

void PluginProcessor::updateDspParameters()
{
    inputGain.setGainDecibels (params.inputGain.get());
    outputGain.setGainDecibels (params.outputGain.get());

    using Kind = Binding::Kind;

    for (const auto& binding : bindings)
    {
        const auto value = binding.kind == Kind::toggle ? (static_cast<juce::AudioParameterBool*> (binding.parameter)->get() ? 1.0f : 0.0f)
                         : binding.kind == Kind::choice ? (float) static_cast<juce::AudioParameterChoice*> (binding.parameter)->getIndex()
                                                        : static_cast<juce::AudioParameterFloat*> (binding.parameter)->get();
        binding.value->store (value, std::memory_order_relaxed);
    }

    // Mapped values come from their macro (the host may be automating the macro).
    if (liveMacros->anyMapped())
    {
        std::array<float, LiveMacros::numMacros> macros {};
        for (size_t m = 0; m < macros.size(); ++m)
            macros[m] = macroParams[m] != nullptr ? macroParams[m]->get() / 100.0f : 0.0f;
        for (size_t i = 0; i < bindings.size(); ++i)
            if (const auto m = liveMacros->getMacro (i); m >= 0)
                bindings[i].value->store (macroTarget (i, macros[(size_t) m]), std::memory_order_relaxed);
    }
}

//==============================================================================
int PluginProcessor::findBinding (const juce::String& param) const
{
    for (size_t i = 0; i < bindings.size(); ++i)
        if (bindings[i].parameter->getParameterID() == param)
            return (int) i;
    return -1;
}

float PluginProcessor::macroTarget (size_t binding, float macroValue) const
{
    const auto value = liveMacros->target (binding, macroValue);
    return bindings[binding].kind == Binding::Kind::number ? value : std::round (value); // switches and choices step
}

juce::var PluginProcessor::describeLiveMacros() const
{
    juce::Array<juce::var> result;
    for (int m = 0; m < LiveMacros::numMacros; ++m)
    {
        juce::Array<juce::var> maps;
        for (size_t i = 0; i < bindings.size(); ++i)
            if (liveMacros->getMacro (i) == m)
            {
                auto* map = new juce::DynamicObject();
                map->setProperty ("param", bindings[i].parameter->getParameterID());
                map->setProperty ("min", liveMacros->getMin (i));
                map->setProperty ("max", liveMacros->getMax (i));
                maps.add (juce::var (map));
            }
        auto* macro = new juce::DynamicObject();
        macro->setProperty ("name", liveMacros->names[(size_t) m]);
        macro->setProperty ("value", macroParams[(size_t) m] != nullptr ? macroParams[(size_t) m]->get() / 100.0f : 0.0f);
        macro->setProperty ("maps", maps);
        result.add (juce::var (macro));
    }
    return result;
}

bool PluginProcessor::mapLiveMacro (int index, const juce::String& param, float min, float max)
{
    const auto binding = findBinding (param);
    if (binding < 0 || index < 0 || index >= LiveMacros::numMacros)
        return false;
    liveMacros->map ((size_t) binding, index, min, max);
    syncLiveMacros();
    return true;
}

void PluginProcessor::unmapLiveMacro (const juce::String& param)
{
    if (const auto binding = findBinding (param); binding >= 0)
        liveMacros->unmap ((size_t) binding);
}

void PluginProcessor::nameLiveMacro (int index, const juce::String& name)
{
    if (index >= 0 && index < LiveMacros::numMacros)
        liveMacros->names[(size_t) index] = name.trim().substring (0, 30);
}

void PluginProcessor::syncLiveMacros()
{
    if (! liveMacros->anyMapped())
        return;
    for (size_t i = 0; i < bindings.size(); ++i)
        if (const auto m = liveMacros->getMacro (i); m >= 0 && macroParams[(size_t) m] != nullptr)
        {
            auto* parameter = bindings[i].parameter;
            const auto normal = parameter->convertTo0to1 (macroTarget (i, macroParams[(size_t) m]->get() / 100.0f));
            if (std::abs (parameter->getValue() - normal) > 1.0e-5f)
                parameter->setValueNotifyingHost (normal);
        }
}

void PluginProcessor::sendLiveClock (double bpm, int numSamples) noexcept
{
    // Live mode's song is the loop: Start when the looper starts recording or playing, Stop
    // when it stops or is cleared. The beats run at the Live tempo from that start.
    const auto state = looper.getState();
    const auto running = state != Looper::State::empty && state != Looper::State::stopped;
    if (running && ! liveClockRunning)
        liveClockBeat = 0.0;
    liveClockRunning = running;

    const auto rate = getSampleRate() > 0.0 ? getSampleRate() : 48000.0;
    const auto beats = running ? bpm / 60.0 * numSamples / rate : 0.0;
    midiClock.sender.span (running, liveClockBeat, liveClockBeat + beats, bpm, 0, numSamples);
    liveClockBeat += beats;
}

double PluginProcessor::getLiveTempo() noexcept
{
    // The MIDI clock being followed, else the echo card's tap, else the host's tempo (in the
    // plug-in), else the looper's, which follows the setlist song.
    if (const auto clock = midiClock.getFollowedBpm(); clock > 0.0)
        return clock;

    if (const auto tapped = echoTapTempo.load (std::memory_order_relaxed); tapped > 0.0)
        return tapped;

    if (auto* head = getPlayHead())
        if (const auto position = head->getPosition())
            if (const auto bpm = position->getBpm(); bpm.hasValue() && *bpm > 0.0)
                return *bpm;

    return looper.getBpm();
}

void PluginProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;

    const auto numIn      = getTotalNumInputChannels();
    const auto numOut     = getTotalNumOutputChannels();
    const auto numSamples = buffer.getNumSamples();

    // The clock out's messages are due when this block's samples are heard.
    midiClock.sender.beginBlock (juce::Time::getMillisecondCounterHiRes() + midiClock.getAheadMs(), getSampleRate(), numSamples);

    if (dawMode.load())
    {
        // The raw mic goes to the DAW engine (recorded dry, monitored through the
        // armed track's inserts); the engine writes the mix over the buffer.
        auto inputLevel = 0.0f;
        for (int ch = 0; ch < numIn; ++ch)
            inputLevel = juce::jmax (inputLevel, buffer.getMagnitude (ch, 0, numSamples));
        updatePeak (inputPeak, inputLevel);
        inputChannels = numIn;

        // Mapped controls (MIDI learn's "daw:" targets) drive the DAW and don't play notes.
        midiMap.process (midi, false);
        midiMap.removeMapped (midi);

        // The standalone app passes the MIDI input here (MIDI tracks play and record it).
        dawEngine.process (buffer, numOut, numSamples, buffer.getArrayOfReadPointers(), numIn, &midi);
        midi.clear();
        applyPeakGuard (buffer, numOut, numSamples);
        updatePeak (outputPeak, buffer.getMagnitude (0, numSamples));
        return;
    }

    // Mapped pedals, knobs and keys (MIDI learn). Looper pedals act before this block's audio.
    midiMap.process (midi);

    // The app's Live mic can be any of the interface's inputs: swap it into input 1, where the
    // rest of this block (and the effects) expect it.
    if (numIn > 1 && juce::JUCEApplicationBase::isStandaloneApp())
        swapLiveInput (buffer, juce::jmin (liveInput.load (std::memory_order_relaxed), numIn - 1), numSamples);

    // Keep the raw mic for the recorder before anything touches it.
    const auto recording = recorder.isRecording();
    const auto dryLength = juce::jmin (numSamples, dryInput.getNumSamples());

    const auto capturing = liveCapture.isOn();

    if ((recording || capturing) && numIn > 0)
    {
        dryInput.copyFrom (0, 0, buffer, 0, 0, dryLength);
        if (dryLength < numSamples)
            dryInput.clear(); // oversized block: the dry file gets silence rather than garbage
    }
    else if (capturing)
        dryInput.clear(); // no input: Capture keeps silence for the dry channel

    updateDspParameters();
    followChords (buffer, numIn, numSamples, midi); // before the mic is copied over the other inputs

    // A mono mic feeds every output channel so stereo effects have signal on both sides.
    // The app has the interface's every input: Live mode uses the first, as a mono mic.
    if (numIn == 1 || (numIn > 1 && juce::JUCEApplicationBase::isStandaloneApp()))
        for (int ch = 1; ch < numOut; ++ch)
            buffer.copyFrom (ch, 0, buffer, 0, 0, numSamples);
    else
        for (auto ch = numIn; ch < numOut; ++ch)
            buffer.clear (ch, 0, numSamples);

    auto block = juce::dsp::AudioBlock<float> (buffer).getSubsetChannelBlock (0, (size_t) numOut);
    const fx::Context context (block);

    inputGain.process (context);
    updatePeak (inputPeak, buffer.getMagnitude (0, numSamples));

    // The Practice view follows the singer's own pitch, before any effect touches it.
    pitchTap.process (buffer.getReadPointer (0), numSamples, multitrack.getPosition());
    soundCheck.capture (buffer.getReadPointer (0), numSamples); // the same raw mic, for Sound check

    const auto liveTempo = getLiveTempo();
    chain.setTempo (liveTempo);

    if (! dryCompare.load())
        chain.process (context);

    outputGain.process (context);

    // The MIDI instruments (a keyboard, a drum kit): not through the voice's effects or limiter.
    const auto playing = numSamples <= instrumentBuffer.getNumSamples()
                         && liveInstruments.render (instrumentBuffer, numSamples, &midi, removeMappedMidi);

    // The looper hears the voice before the limiter (and the instruments); its layers are added after it.
    const auto looping = looper.getState() != Looper::State::empty || looper.hasPendingCommands();
    const auto loopChunk = loopInput.getNumSamples();
    if (looping)
        for (int ch = 0; ch < juce::jmin (2, numOut); ++ch)
        {
            loopInput.copyFrom (ch, 0, buffer, ch, 0, juce::jmin (numSamples, loopChunk));
            if (playing)
                loopInput.addFrom (ch, 0, instrumentBuffer, ch, 0, juce::jmin (numSamples, loopChunk));
        }

    limiter.process (context);

    if (playing)
    {
        if (numOut == 1)
        {
            buffer.addFrom (0, 0, instrumentBuffer, 0, 0, numSamples, 0.5f);
            buffer.addFrom (0, 0, instrumentBuffer, 1, 0, numSamples, 0.5f);
        }
        else
            for (int ch = 0; ch < 2; ++ch)
                buffer.addFrom (ch, 0, instrumentBuffer, ch, 0, numSamples);

        if (! looping)
            applyPeakGuard (buffer, numOut, numSamples); // with the looper, its own guard comes next
    }

    if (looping)
    {
        for (int start = 0; start < numSamples; start += loopChunk)
        {
            const auto length = juce::jmin (loopChunk, numSamples - start);
            if (start > 0)
                for (int ch = 0; ch < juce::jmin (2, numOut); ++ch)
                    loopInput.copyFrom (ch, 0, buffer, ch, start, length); // oversized block: limited, but rare

            juce::AudioBuffer<float> output (buffer.getArrayOfWritePointers(), juce::jmin (2, numOut), start, length);
            looper.process (loopInput, output, juce::jmin (2, numOut), length);
        }
        applyPeakGuard (buffer, numOut, numSamples);
    }

    sendLiveClock (liveTempo, numSamples);

    // Where this block sits on the multitrack timeline. The playback is added after the
    // voice is recorded, so takes contain only the voice.
    const auto timelinePosition = multitrack.getPosition();

    // The computer's sound: now for the ears, and delayed by the round trip for the takes
    // (so it lines up with the voice that was sung to it).
    const auto computer = computerAudio.read (computerMonitor.getArrayOfWritePointers(),
                                              computerRecord.getArrayOfWritePointers(), numSamples);
    const auto computerInTakes = computer && computerInRecordings.load();

    if (recording || capturing)
    {
        // Write in chunks the dry buffer can cover so both files stay sample-aligned.
        const auto playingBacking = multitrack.isPlaying();

        for (int start = 0; start < numSamples; start += dryInput.getNumSamples())
        {
            const auto length = juce::jmin (dryInput.getNumSamples(), numSamples - start);
            std::array<const float*, 2> output { buffer.getReadPointer (0, start),
                                                 buffer.getReadPointer (juce::jmin (1, numOut - 1), start) };

            if (computerInTakes)
            {
                // The take is the voice with the computer audio under it.
                for (int ch = 0; ch < 2; ++ch)
                {
                    juce::FloatVectorOperations::add (recordMix.getWritePointer (ch), output[(size_t) ch],
                                                      computerRecord.getReadPointer (ch, start), length);
                    output[(size_t) ch] = recordMix.getReadPointer (ch);
                }
                limitRecordMix (length);
            }

            if (recording)
                recorder.write (output.data(), dryInput.getReadPointer (0), length, timelinePosition + start, playingBacking);

            if (capturing)
            {
                // The voice after the limiter and the looper, and the raw mic. Capture keeps the
                // timeline position while the backing plays so a capture can sit against it.
                const std::array<const float*, 3> kept { output[0], output[1], dryInput.getReadPointer (0) };
                liveCapture.write (kept.data(), length, playingBacking ? timelinePosition + start : -1);
            }
        }
    }

    if (computer)
    {
        if (numOut == 1)
        {
            buffer.addFrom (0, 0, computerMonitor, 0, 0, numSamples, 0.5f);
            buffer.addFrom (0, 0, computerMonitor, 1, 0, numSamples, 0.5f);
        }
        else
            for (int ch = 0; ch < 2; ++ch)
                buffer.addFrom (ch, 0, computerMonitor, ch, 0, numSamples);
        applyPeakGuard (buffer, numOut, numSamples);
    }

    if (multitrack.isPlaying())
    {
        // The backing on its own first, measured for auto level (the voice's next block
        // aims over it), then added under the voice.
        const auto chunk = backingBuffer.getNumSamples();
        const auto channels = juce::jmin (numOut, backingBuffer.getNumChannels());
        for (int start = 0; start < numSamples; start += chunk)
        {
            const auto length = juce::jmin (chunk, numSamples - start);
            backingBuffer.clear();
            multitrack.process (backingBuffer, channels, length);
            for (int ch = 0; ch < channels; ++ch)
                buffer.addFrom (ch, start, backingBuffer, ch, 0, length);
            backingMeter.process (juce::dsp::AudioBlock<float> (backingBuffer).getSubsetChannelBlock (0, (size_t) channels)
                                                                               .getSubBlock (0, (size_t) length));
        }
        autoLevelModule.setReference (backingMeter.getMomentary());
        backingWasPlaying = true;
        applyPeakGuard (buffer, numOut, numSamples);
    }
    else if (backingWasPlaying)
    {
        backingMeter.reset();
        autoLevelModule.setReference (fx::modules::AutoLevel::silence);
        backingWasPlaying = false;
    }

    if (outputMuted.load())
        buffer.clear();

    updatePeak (outputPeak, buffer.getMagnitude (0, numSamples));
}

void PluginProcessor::followChords (const juce::AudioBuffer<float>& buffer, int numIn, int numSamples,
                                    const juce::MidiBuffer& midi) noexcept
{
    // The keys down, kept up to date even while nothing follows them.
    for (const auto metadata : midi)
    {
        const auto message = metadata.getMessage();
        if (message.isNoteOn())
            heldKeys.set ((size_t) message.getNoteNumber());
        else if (message.isNoteOff())
            heldKeys.reset ((size_t) message.getNoteNumber());
        else if (message.isAllNotesOff() || message.isAllSoundOff())
            heldKeys.reset();
    }

    // The vocoder plays the keys held, else the same chords the harmonizer would follow.
    auto* vocoder = vocoderModule;
    const auto vocoding = vocoder != nullptr && vocoder->isOn();
    if (! pitchModule.isFollowingChords() && ! vocoding)
        return;

    using Pitch = fx::modules::Pitch;

    // The autotune key, when it's a major or minor one, as a hint for the chords.
    const auto scale = juce::roundToInt (pitchModule.tuneScale.load (std::memory_order_relaxed));
    const auto key = juce::roundToInt (pitchModule.tuneKey.load (std::memory_order_relaxed));
    chordFollower.setKeyMask (scale == 1 || scale == 2 ? analysis::getKeyMask (key, scale == 2) : 0);

    if (heldKeys.any() || pitchModule.getHarmonySource() == Pitch::midiKeys)
    {
        // Held keys decide; released, the last chord they made stays.
        chordFollower.setHeldNotes (heldKeys);
    }
    else if (pitchModule.getHarmonySource() == Pitch::instrumentInput)
    {
        // The second input (a guitar or keyboard on input 2 of the interface).
        if (numIn > 1)
            chordFollower.pushAudio (buffer.getReadPointer (1), numSamples);
    }
    else if (const auto chord = multitrack.getBackingChord (multitrack.getPosition()); chord.isValid())
    {
        chordFollower.setChord (chord);
    }

    const auto chord = chordFollower.getChord();
    pitchModule.setChord (chord);
    if (vocoding)
        vocoder->setMusic (heldKeys, chord, key);
}

analysis::Chord PluginProcessor::getHarmonyChord() const noexcept
{
    if (dawMode.load())
        return dawEngine.getHarmonyChord();

    return analysis::Chord::unpack (pitchModule.getEngine().harmonyChord.load (std::memory_order_relaxed));
}

void PluginProcessor::applyPeakGuard (juce::AudioBuffer<float>& buffer, int numChannels, int numSamples) noexcept
{
    constexpr auto ceiling = 0.89125f; // -1 dB

    for (int i = 0; i < numSamples; ++i)
    {
        float peak = 0.0f;
        for (int ch = 0; ch < numChannels; ++ch)
            peak = juce::jmax (peak, std::abs (buffer.getSample (ch, i)));

        if (peak * mixGuardGain > ceiling)
            mixGuardGain = ceiling / peak; // instant attack: never overshoots
        else
            mixGuardGain += (1.0f - mixGuardGain) * mixGuardRelease;

        if (mixGuardGain < 0.9999f)
            for (int ch = 0; ch < numChannels; ++ch)
                buffer.setSample (ch, i, buffer.getSample (ch, i) * mixGuardGain);
    }
}

void PluginProcessor::limitRecordMix (int numSamples) noexcept
{
    // The same transparent -1 dB guard as the output's, with its own gain (the take's mix
    // isn't the one you hear: its computer audio is delayed).
    constexpr auto ceiling = 0.89125f;
    auto* left = recordMix.getWritePointer (0);
    auto* right = recordMix.getWritePointer (1);

    for (int i = 0; i < numSamples; ++i)
    {
        const auto peak = juce::jmax (std::abs (left[i]), std::abs (right[i]));
        if (peak * recordGuardGain > ceiling)
            recordGuardGain = ceiling / peak;
        else
            recordGuardGain += (1.0f - recordGuardGain) * mixGuardRelease;

        if (recordGuardGain < 0.9999f)
        {
            left[i] *= recordGuardGain;
            right[i] *= recordGuardGain;
        }
    }
}

//==============================================================================
int PluginProcessor::getNumPrograms()
{
    return (int) getPresets().size();
}

void PluginProcessor::setCurrentProgram (int index)
{
    const auto& presets = getPresets();

    if (! juce::isPositiveAndBelow (index, (int) presets.size()))
        return;

    if (juce::MessageManager::existsAndIsCurrentThread())
        liveHistory.label (juce::String ("Load preset ") + presets[(size_t) index].name);
    currentPreset = index;
    applyPreset (*this, presets[(size_t) index]);

    juce::StringArray order;
    for (const auto* key : presets[(size_t) index].order)
        order.add (key);
    setChainOrder (order);
}

juce::StringArray PluginProcessor::getChainOrder() const
{
    auto& live = const_cast<fx::FxChain&> (chain);
    juce::StringArray keys;
    for (const auto index : live.getOrder())
        keys.add (juce::String (fx::getModuleKey (live[index].getType())));
    return keys;
}

void PluginProcessor::setChainOrder (const juce::StringArray& keys)
{
    std::vector<int> order;
    std::vector<bool> placed ((size_t) chain.size(), false);

    for (const auto& key : keys)
        for (int i = 0; i < chain.size(); ++i)
            if (! placed[(size_t) i] && key.trim() == fx::getModuleKey (chain[i].getType()))
            {
                order.push_back (i);
                placed[(size_t) i] = true;
            }

    // A saved order names every effect there was when it was saved. An effect added
    // since (the opto, the plate...) goes right after the effect before it in the standard
    // order, so it lands where it belongs instead of at the end. A short list (a few keys
    // to put first) keeps the rest after it in the standard order.
    const auto savedWhole = (int) order.size() >= chain.size() - 4;

    for (int i = 0; i < chain.size(); ++i)
    {
        if (placed[(size_t) i])
            continue;

        auto at = order.end();
        if (savedWhole)
            at = order.begin();
        for (int before = i - 1; before >= 0 && savedWhole; --before)
            if (const auto found = std::find (order.begin(), order.end(), before); found != order.end())
            {
                at = found + 1;
                break;
            }

        order.insert (at, i);
        placed[(size_t) i] = true;
    }

    // Feedback protection always listens last, to what goes out to the speakers (a ring
    // notched before the echo or reverb would still ring in their tails).
    for (int i = 0; i < chain.size(); ++i)
        if (fx::isLiveOnly (chain[i].getType()))
            if (const auto found = std::find (order.begin(), order.end(), i); found != order.end())
            {
                order.erase (found);
                order.push_back (i);
            }

    chain.setOrder (order);
}

juce::ValueTree PluginProcessor::captureLiveChain() const
{
    juce::ValueTree inserts ("INSERTS");
    auto& live = const_cast<fx::FxChain&> (chain);

    for (const auto index : live.getOrder())
    {
        auto& module = live[index];
        if (fx::isLiveOnly (module.getType()))
            continue; // feedback protection belongs to the room, not to the sound (and the DAW has none)
        // On: any of its switches, read from the parameters (the module's own values
        // only catch up in the next block).
        bool on = false;
        for (int v = 0; v < module.getNumValues() && ! on; ++v)
            if (auto* parameter = state.getParameter (module.getValueId (v)); parameter != nullptr && module.isSwitch (v))
                on = parameter->getValue() >= 0.5f;
        if (! on)
            continue;

        juce::ValueTree insert ("INSERT");
        insert.setProperty ("type", juce::String (fx::getModuleKey (module.getType())), nullptr);
        for (int v = 0; v < module.getNumValues(); ++v)
        {
            const auto& id = module.getValueId (v);
            if (auto* parameter = state.getParameter (id))
                insert.setProperty (juce::Identifier (id), parameter->convertFrom0to1 (parameter->getValue()), nullptr);
        }
        inserts.appendChild (insert, nullptr);
    }

    return inserts;
}

void PluginProcessor::applyLiveChain (const juce::ValueTree& inserts)
{
    const auto set = [this] (const juce::String& id, float value)
    {
        if (auto* parameter = state.getParameter (id))
            parameter->setValueNotifyingHost (parameter->convertTo0to1 (value));
    };

    for (int m = 0; m < chain.size(); ++m)
        for (int v = 0; v < chain[m].getNumValues(); ++v)
            if (chain[m].isSwitch (v) && ! Parameters::belongsToRoom (chain[m].getValueId (v)))
                set (chain[m].getValueId (v), 0.0f);

    juce::StringArray order;
    for (const auto& insert : inserts)
    {
        const auto key = insert["type"].toString();
        auto* module = [&]() -> fx::Module*
        {
            for (int m = 0; m < chain.size(); ++m)
                if (key == fx::getModuleKey (chain[m].getType()))
                    return &chain[m];
            return nullptr;
        }();
        if (module == nullptr || order.contains (key) || fx::isLiveOnly (module->getType()) || fx::isDawOnly (module->getType()))
            continue; // a plug-in, a second one of an effect (Live has one of each), or one too slow for a live mic

        for (int v = 0; v < module->getNumValues(); ++v)
            if (const juce::Identifier id (module->getValueId (v)); insert.hasProperty (id))
                set (id.toString(), (float) insert[id]);
        order.add (key);
    }

    setChainOrder (order);

    // A chain with its own macros (the factory vocal chains) brings them: names, where the
    // knobs start and what they turn (MAP slot: the effect's place in `inserts`). Without
    // any, the macros stay as they were.
    if (const auto macros = inserts.getChildWithName ("MACROS"); macros.isValid())
    {
        liveMacros->unmapAll();
        liveMacros->names.fill ({});
        for (const auto& macro : macros)
        {
            const auto index = (int) macro.getProperty ("index", -1);
            if (index < 0 || index >= LiveMacros::numMacros)
                continue;
            liveMacros->names[(size_t) index] = macro.getProperty ("name").toString();
            if (auto* knob = macroParams[(size_t) index])
                knob->setValueNotifyingHost (knob->convertTo0to1 ((float) macro.getProperty ("value", 0.0f) * 100.0f));
            for (const auto& map : macro)
            {
                const auto slot = inserts.getChild ((int) map.getProperty ("slot", -1));
                if (! order.contains (slot["type"].toString()))
                    continue; // an effect Live left out
                if (const auto binding = findBinding (map.getProperty ("param").toString()); binding >= 0)
                    liveMacros->map ((size_t) binding, index, (float) map.getProperty ("min"), (float) map.getProperty ("max"));
            }
        }
        syncLiveMacros();
    }
}

const juce::String PluginProcessor::getProgramName (int index)
{
    const auto& presets = getPresets();
    return juce::isPositiveAndBelow (index, (int) presets.size()) ? presets[(size_t) index].name : "";
}

void PluginProcessor::setCaptureSeconds (double seconds)
{
    captureSeconds = juce::jmax (0.0, seconds);
    dawEngine.setCaptureSeconds (captureSeconds.load()); // the DAW's armed inputs follow the same setting
    if (getSampleRate() > 0.0)
        liveCapture.configure (getSampleRate(), 3, captureSeconds.load());
}

juce::String PluginProcessor::setModuleFile (fx::ModuleType type, const juce::File& file)
{
    auto* module = chain.find (type);
    if (module == nullptr || ! module->usesFile())
        return "This effect doesn't use files.";

    if (const auto error = module->loadFile (file); error.isNotEmpty())
        return error;

    if (file != juce::File())
        if (const auto choice = module->getFileChoice(); choice.valueId.isNotEmpty())
            if (auto* parameter = state.getParameter (choice.valueId))
                parameter->setValueNotifyingHost (parameter->convertTo0to1 (choice.index));

    return {};
}

juce::File PluginProcessor::getModuleFile (fx::ModuleType type) const
{
    const auto* module = const_cast<fx::FxChain&> (chain).find (type);
    return module != nullptr ? module->getFile() : juce::File();
}

void PluginProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    if (juce::MessageManager::existsAndIsCurrentThread())
        syncLiveMacros(); // mapped values as their macros have them
    auto tree = state.copyState();
    tree.setProperty ("preset", currentPreset.load(), nullptr);
    tree.setProperty ("chainOrder", getChainOrder().joinIntoString (","), nullptr);

    // The Live macros: names and mappings (their values are the macro parameters).
    juce::ValueTree macros ("LIVE_MACROS");
    for (int m = 0; m < LiveMacros::numMacros; ++m)
    {
        juce::ValueTree macro ("MACRO");
        macro.setProperty ("index", m, nullptr);
        macro.setProperty ("name", liveMacros->names[(size_t) m], nullptr);
        for (size_t i = 0; i < bindings.size(); ++i)
            if (liveMacros->getMacro (i) == m)
            {
                juce::ValueTree map ("MAP");
                map.setProperty ("param", bindings[i].parameter->getParameterID(), nullptr);
                map.setProperty ("min", liveMacros->getMin (i), nullptr);
                map.setProperty ("max", liveMacros->getMax (i), nullptr);
                macro.appendChild (map, nullptr);
            }
        if (macro.getNumChildren() > 0 || liveMacros->names[(size_t) m].isNotEmpty())
            macros.appendChild (macro, nullptr);
    }
    if (macros.getNumChildren() > 0)
        tree.appendChild (macros, nullptr);

    // The effects' files, by module key.
    juce::ValueTree files ("MODULE_FILES");
    for (int i = 0; i < chain.size(); ++i)
        if (const auto& module = chain[i]; module.usesFile() && module.getFile() != juce::File())
            files.setProperty (fx::getModuleKey (module.getType()), module.getFile().getFullPathName(), nullptr);
    if (files.getNumProperties() > 0)
        tree.appendChild (files, nullptr);

    // Feedback protection's fixed notches (from Ring out): the room's, kept with the session.
    if (auto* guard = chain.find<fx::modules::FeedbackGuardModule>())
        if (const auto fixed = guard->getGuard().getFixedNotches(); ! fixed.empty())
        {
            juce::ValueTree notches ("FEEDBACK_NOTCHES");
            for (const auto& notch : fixed)
            {
                juce::ValueTree n ("NOTCH");
                n.setProperty ("hz", notch.hz, nullptr);
                n.setProperty ("cut", notch.cutDb, nullptr);
                notches.appendChild (n, nullptr);
            }
            tree.appendChild (notches, nullptr);
        }
    if (juce::JUCEApplicationBase::isStandaloneApp() && (setlist.size() > 0 || setlist.getFile() != juce::File()))
        tree.appendChild (setlist.getSnapshot(), nullptr); // the app's setlist survives a restart
    if (juce::JUCEApplicationBase::isStandaloneApp() && juce::MessageManager::existsAndIsCurrentThread())
        if (auto singAlong = multitrack.saveSession(); singAlong.getNumChildren() > 0)
            tree.appendChild (singAlong, nullptr); // the sing-along rows survive a restart

    if (auto xml = tree.createXml())
        copyXmlToBinary (*xml, destData);
}

void PluginProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
    {
        if (xml->hasTagName (state.state.getType()))
        {
            auto tree = juce::ValueTree::fromXml (*xml);
            currentPreset = (int) tree.getProperty ("preset", 0);
            // The effects' order (a state from before orders existed: the standard one).
            setChainOrder (juce::StringArray::fromTokens (tree.getProperty ("chainOrder").toString(), ",", ""));
            tree.removeProperty ("chainOrder", nullptr);

            liveMacros->unmapAll();
            liveMacros->names.fill ({});
            if (const auto macros = tree.getChildWithName ("LIVE_MACROS"); macros.isValid())
            {
                for (const auto& macro : macros)
                {
                    const auto index = (int) macro.getProperty ("index", -1);
                    if (index < 0 || index >= LiveMacros::numMacros)
                        continue;
                    liveMacros->names[(size_t) index] = macro.getProperty ("name").toString();
                    for (const auto& map : macro)
                        if (const auto binding = findBinding (map.getProperty ("param").toString()); binding >= 0)
                            liveMacros->map ((size_t) binding, index, (float) map.getProperty ("min"), (float) map.getProperty ("max"));
                }
                tree.removeChild (macros, nullptr);
            }
            if (const auto saved = tree.getChildWithName ("SETLIST"); saved.isValid())
            {
                if (juce::JUCEApplicationBase::isStandaloneApp())
                    setlist.restore (saved);
                tree.removeChild (saved, nullptr);
            }

            if (const auto singAlong = tree.getChildWithName ("SINGALONG"); singAlong.isValid())
            {
                if (juce::JUCEApplicationBase::isStandaloneApp() && juce::MessageManager::existsAndIsCurrentThread())
                    multitrack.restoreSession (singAlong);
                tree.removeChild (singAlong, nullptr);
            }

            if (auto* guard = chain.find<fx::modules::FeedbackGuardModule>())
            {
                std::vector<fx::FeedbackGuard::Notch> fixed;
                const auto notches = tree.getChildWithName ("FEEDBACK_NOTCHES");
                for (const auto& n : notches)
                    fixed.push_back ({ (float) n.getProperty ("hz", 0.0f), (float) n.getProperty ("cut", 0.0f), true });
                guard->getGuard().setFixedNotches (fixed);
                tree.removeChild (notches, nullptr);
            }

            const auto files = tree.getChildWithName ("MODULE_FILES");
            tree.removeChild (files, nullptr);
            for (int i = 0; i < chain.size(); ++i)
                if (auto& module = chain[i]; module.usesFile())
                {
                    const auto path = files.getProperty (fx::getModuleKey (module.getType())).toString();
                    const auto error = module.loadFile (juce::File::isAbsolutePath (path) ? juce::File (path) : juce::File());
                    if (error.isNotEmpty())
                        juce::Logger::writeToLog ("[MicFX] " + error);
                }

            state.replaceState (tree);
            liveHistory.clear(); // the loaded sound is where undo starts
        }
    }
}

//==============================================================================
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new PluginProcessor();
}
