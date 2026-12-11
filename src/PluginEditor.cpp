#include "PluginEditor.h"
#include "instruments/InstrumentProcessor.h"
#include "instruments/Registry.h"
#include "AudioImport.h"
#include "Presets.h"
#include "FactoryChains.h"
#include "analysis/Key.h"
#include "WebUIData.h"

#if JucePlugin_Build_Standalone
 #include <juce_audio_utils/juce_audio_utils.h>
 #include <juce_audio_plugin_client/Standalone/juce_StandaloneFilterWindow.h>
#endif

namespace
{
    // Keeps the WebView on our bundled page; links can't navigate it elsewhere.
    struct SinglePageBrowser final : juce::WebBrowserComponent
    {
        using WebBrowserComponent::WebBrowserComponent;

        bool pageAboutToLoad (const juce::String& newURL) override
        {
            return newURL == getResourceProviderRoot();
        }
    };

    juce::String getMimeType (const juce::String& fileName)
    {
        const auto extension = fileName.fromLastOccurrenceOf (".", false, false).toLowerCase();

        if (extension == "html")  return "text/html; charset=utf-8";
        if (extension == "css")   return "text/css; charset=utf-8";
        if (extension == "js")    return "text/javascript; charset=utf-8";
        if (extension == "json")  return "application/json; charset=utf-8";
        if (extension == "svg")   return "image/svg+xml";
        if (extension == "png")   return "image/png";
        if (extension == "woff2") return "font/woff2";

        return "application/octet-stream";
    }

    juce::PropertiesFile::Options settingsOptions()
    {
        juce::PropertiesFile::Options options;
        options.applicationName     = "MicFX";
        options.filenameSuffix      = ".settings";
        options.folderName          = "MicFX";
        options.osxLibrarySubFolder = "Application Support";
        return options;
    }

   #if JucePlugin_Build_Standalone
    // The app's audio interface: its open inputs by name (the ones the app receives).
    juce::StringArray getActiveInputNames()
    {
        juce::StringArray names;
        if (auto* holder = juce::StandalonePluginHolder::getInstance())
            if (auto* device = holder->deviceManager.getCurrentAudioDevice())
            {
                const auto all = device->getInputChannelNames();
                const auto active = device->getActiveInputChannels();
                for (int i = 0; i < all.size(); ++i)
                    if (active[i] && names.size() < PluginProcessor::maxAppInputs)
                        names.add (all[i]);
            }
        return names;
    }
   #endif

    float toDecibels (std::atomic<float>& peak)
    {
        return juce::Decibels::gainToDecibels (peak.exchange (0.0f), -100.0f);
    }
}

//==============================================================================
// Defined here rather than in PluginProcessor.cpp so the processor builds without
// the WebView (the test runner uses it headless).
juce::AudioProcessorEditor* PluginProcessor::createEditor()
{
    return new PluginEditor (*this);
}

//==============================================================================
PluginEditor::PluginEditor (PluginProcessor& p)
    : AudioProcessorEditor (&p), processorRef (p), settings (settingsOptions())
{
    webView = std::make_unique<SinglePageBrowser> (createOptions());

    auto& multitrack = processorRef.getMultitrack();
    multitrack.onTracksChanged = [this] { webView->emitEventIfBrowserIsVisible ("tracks", juce::var()); };
    multitrack.onError = [this] (const juce::String& message) { webView->emitEventIfBrowserIsVisible ("trackError", message); };

    // Attach every relay created in createOptions() to its parameter.
    auto* undoManager = processorRef.getState().undoManager;
    size_t slider = 0, toggle = 0, combo = 0;

    for (auto* parameter : processorRef.getParameters())
    {
        auto& ranged = *dynamic_cast<juce::RangedAudioParameter*> (parameter);

        if (dynamic_cast<juce::AudioParameterBool*> (parameter) != nullptr)
            toggleAttachments.push_back (std::make_unique<juce::WebToggleButtonParameterAttachment> (ranged, *toggleRelays[toggle++], undoManager));
        else if (dynamic_cast<juce::AudioParameterChoice*> (parameter) != nullptr)
            comboAttachments.push_back (std::make_unique<juce::WebComboBoxParameterAttachment> (ranged, *comboRelays[combo++], undoManager));
        else
            sliderAttachments.push_back (std::make_unique<juce::WebSliderParameterAttachment> (ranged, *sliderRelays[slider++], undoManager));
    }

    daw = std::make_unique<DawBridge> (processorRef, settings,
                                       [this] (const juce::Identifier& event, const juce::var& payload)
                                       { webView->emitEventIfBrowserIsVisible (event, payload); },
                                       [this] { return getRoundTripLatency(); });

    practice = std::make_unique<Practice> (processorRef, settings,
                                           [this] (const juce::Identifier& event, const juce::var& payload)
                                           { webView->emitEventIfBrowserIsVisible (event, payload); },
                                           [this] { return getDeviceLatency(); });
    practice->outputLatency = [this] { return getOutputLatency(); };

   #if JucePlugin_Build_Standalone
    // The app's audio interface: its open inputs by name, for the tracks' input pickers.
    if (juce::JUCEApplicationBase::isStandaloneApp())
        daw->inputNames = [] { return getActiveInputNames(); };
   #endif

    processorRef.getSoundCheck().onChange = [this] (const juce::var& status)
    { webView->emitEventIfBrowserIsVisible ("soundCheck", status); };

    processorRef.getLiveHistory().onChange = [this]
    { webView->emitEventIfBrowserIsVisible ("liveHistory", describeLiveHistory()); };

    // MIDI learn tells the page what it learned, and passes on the actions only the page
    // can do (record, scenes).
    {
        auto& map = processorRef.getMidiMap();
        map.onLearned = [this] (const MidiMap::Mapping& m)
        {
            auto* learned = new juce::DynamicObject();
            learned->setProperty ("target", m.target);
            learned->setProperty ("name", MidiMap::describe (m));
            learned->setProperty ("midi", describeMidi());
            webView->emitEventIfBrowserIsVisible ("midiLearned", juce::var (learned));
        };
        map.onAction = [this] (const juce::String& action) { webView->emitEventIfBrowserIsVisible ("midiAction", action); };
        map.onDaw = [this] (const juce::String& name, float value)
        {
            auto* event = new juce::DynamicObject();
            event->setProperty ("action", name);
            event->setProperty ("value", value);
            webView->emitEventIfBrowserIsVisible ("dawMidi", juce::var (event));
        };
    }

    // The looper's tempo, lock and volume are app preferences, like the recording folder.
    {
        auto& looper = processorRef.getLooper();
        looper.setTempo (settings.getDoubleValue ("looper.bpm", 120.0), settings.getIntValue ("looper.beatsPerBar", 4));
        looper.setTempoLocked (settings.getBoolValue ("looper.locked", false));
        looper.setVolume ((float) settings.getDoubleValue ("looper.volume", 1.0));
    }

    restoreMidiClock();

    // Which of the interface's inputs is the Live mic is an app preference too.
    processorRef.setLiveInput (settings.getIntValue ("liveInput", 0));

    // Capture keeps the last few minutes of the voice (0 = off); the choice is an app preference.
    processorRef.setCaptureSeconds (60.0 * settings.getDoubleValue ("capture.minutes", PluginProcessor::defaultCaptureSeconds / 60.0));
    // Computer audio: its level and options are remembered; it starts only when you turn it on.
    processorRef.getComputerAudio().setGainDecibels ((float) settings.getDoubleValue ("computerAudio.level", -6.0));
    processorRef.getComputerAudio().setMuteOnSpeakers (settings.getBoolValue ("computerAudio.mute", true));
    processorRef.computerInRecordings = settings.getBoolValue ("computerAudio.inRecordings", true);
    computerAudioWanted = processorRef.getComputerAudio().isOn();
    restoreLiveInstruments();

    addAndMakeVisible (*webView);
    webView->goToURL (juce::WebBrowserComponent::getResourceProviderRoot());

    setResizable (true, true);
    setResizeLimits (900, 560, 10000, 10000); // no real maximum, so full screen fills any display
    setSize (1120, 780);

    startTimerHz (30);
}

PluginEditor::~PluginEditor()
{
    practice.reset();
    daw.reset();

    processorRef.getSoundCheck().onChange = nullptr;
    processorRef.getLiveHistory().onChange = nullptr;

    auto& map = processorRef.getMidiMap();
    map.onLearned = nullptr;
    map.onAction = nullptr;
    map.onDaw = nullptr;

    // The processor (and its tracks) outlive the editor.
    auto& multitrack = processorRef.getMultitrack();
    multitrack.onTracksChanged = nullptr;
    multitrack.onError = nullptr;
}

juce::WebBrowserComponent::Options PluginEditor::createOptions()
{
    auto options = juce::WebBrowserComponent::Options{}
                       .withBackend (juce::WebBrowserComponent::Options::Backend::webview2)
                       .withWinWebView2Options (juce::WebBrowserComponent::Options::WinWebView2{}
                                                    .withUserDataFolder (juce::File::getSpecialLocation (juce::File::tempDirectory)))
                       .withNativeIntegrationEnabled()
                       .withResourceProvider ([] (const auto& url) { return getResource (url); })

                       // -> { [parameterId]: defaultValue }
                       .withNativeFunction ("getParameterDefaults", [this] (const auto&, auto complete)
                       {
                           auto* defaults = new juce::DynamicObject();

                           for (auto* parameter : processorRef.getParameters())
                               if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (parameter))
                                   defaults->setProperty (ranged->getParameterID(),
                                                          ranged->convertFrom0to1 (ranged->getDefaultValue()));

                           complete (juce::var (defaults));
                       })

                       // -> { [parameterId]: { min, max, skew, step, label, default, choices?, bool? } }, for controls the
                       // DAW screen draws itself (track inserts aren't host parameters).
                       .withNativeFunction ("getParameterInfo", [this] (const auto&, auto complete)
                       {
                           auto* info = new juce::DynamicObject();

                           for (auto* parameter : processorRef.getParameters())
                           {
                               auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (parameter);
                               if (ranged == nullptr)
                                   continue;

                               auto* entry = new juce::DynamicObject();
                               const auto& range = ranged->getNormalisableRange();
                               entry->setProperty ("min", range.start);
                               entry->setProperty ("max", range.end);
                               entry->setProperty ("skew", range.skew);
                               entry->setProperty ("step", range.interval);
                               entry->setProperty ("label", ranged->getLabel());
                               entry->setProperty ("default", ranged->convertFrom0to1 (ranged->getDefaultValue()));

                               if (auto* choice = dynamic_cast<juce::AudioParameterChoice*> (parameter))
                               {
                                   juce::Array<juce::var> choices;
                                   for (const auto& c : choice->choices)
                                       choices.add (c);
                                   entry->setProperty ("choices", choices);
                               }

                               if (dynamic_cast<juce::AudioParameterBool*> (parameter) != nullptr)
                                   entry->setProperty ("bool", true);

                               info->setProperty (ranged->getParameterID(), juce::var (entry));
                           }

                           complete (juce::var (info));
                       })

                       // (command, args) -> depends on the command; see DawBridge::handle
                       .withNativeFunction ("daw", [this] (const auto& args, auto complete)
                       {
                           if (daw == nullptr || args.size() == 0)
                           {
                               complete ({});
                               return;
                           }

                           daw->handle (args[0].toString(), args.size() > 1 ? args[1] : juce::var (new juce::DynamicObject()),
                                        std::move (complete));
                       })

                       // -> [{ name, category }]
                       .withNativeFunction ("window", [this] (const auto& args, auto complete)
                       {
                           if (args.size() > 0 && args[0].toString() == "fullScreen")
                               toggleFullScreen();

                           complete (describeWindow());
                       })
                       .withNativeFunction ("help", [] (const auto& args, auto complete)
                       {
                           openHelp (args.size() > 0 ? args[0].toString() : juce::String ("manual"));
                           complete (true);
                       })
                       .withNativeFunction ("getPresets", [] (const auto&, auto complete)
                       {
                           juce::Array<juce::var> list;

                           for (const auto& preset : getPresets())
                           {
                               auto* entry = new juce::DynamicObject();
                               entry->setProperty ("name", preset.name);
                               entry->setProperty ("category", preset.category);
                               list.add (juce::var (entry));
                           }

                           complete (list);
                       })

                       // (action, options) -> see Practice::handle.
                       .withNativeFunction ("practice", [this] (const auto& args, auto complete)
                       {
                           if (practice == nullptr)
                               return complete ({});
                           complete (practice->handle (args.size() > 0 ? args[0].toString() : juce::String(),
                                                       args.size() > 1 ? args[1] : juce::var()));
                       })

                       // (action, options) -> the sound check's state (see SoundCheck::handle); the
                       // "soundCheck" event follows its progress.
                       .withNativeFunction ("soundCheck", [this] (const auto& args, auto complete)
                       {
                           complete (processorRef.getSoundCheck().handle (args.size() > 0 ? args[0].toString() : juce::String(),
                                                                          args.size() > 1 ? args[1] : juce::var()));
                       })

                       // (action, ...) -> the Live chain's order, module keys first to last. "get";
                       // "set" (keys); "move" (key, index: its place among the keys); "last" (key):
                       // to the end, as the sidebar does when it switches an effect on.
                       // Live macros: ("get") -> 8 × { name, value, maps: [{ param, min, max }] };
                       // ("map", index, param, min, max) -> ok; ("unmap", param); ("name", index, name).
                       .withNativeFunction ("liveMacros", [this] (const auto& args, auto complete)
                       {
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String ("get");
                           const auto at = [&] (int i) { return args.size() > i ? args[i] : juce::var(); };
                           if (action == "map")
                           {
                               complete (processorRef.mapLiveMacro ((int) at (1), at (2).toString(), (float) at (3), (float) at (4)));
                               return;
                           }
                           if (action == "unmap")
                               processorRef.unmapLiveMacro (at (1).toString());
                           else if (action == "name")
                               processorRef.nameLiveMacro ((int) at (1), at (2).toString());
                           complete (processorRef.describeLiveMacros());
                       })
                       .withNativeFunction ("chainOrder", [this] (const auto& args, auto complete)
                       {
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String ("get");
                           auto keys = processorRef.getChainOrder();

                           if (action == "set" && args.size() > 1)
                           {
                               keys.clear();
                               if (const auto* list = args[1].getArray())
                                   for (const auto& key : *list)
                                       keys.add (key.toString());
                           }
                           else if ((action == "move" || action == "last") && args.size() > 1)
                           {
                               const auto key = args[1].toString();
                               if (const auto from = keys.indexOf (key); from >= 0)
                               {
                                   keys.remove (from);
                                   const auto to = action == "last" || args.size() < 3 ? keys.size()
                                                                                     : juce::jlimit (0, keys.size(), (int) args[2]);
                                   keys.insert (to, key);
                               }
                           }

                           if (action != "get")
                               processorRef.setChainOrder (keys);

                           juce::Array<juce::var> result;
                           for (const auto& key : processorRef.getChainOrder())
                               result.add (key);
                           complete (juce::var (result));
                       })
                       // (moduleKey, action) -> { file, name, error?, cancelled? }. The file a Live effect plays
                       // through (cabinet, IR reverb): "get", "choose" (a file chooser) or "clear".
                       // (bpm) -> null. The echo card's tap tempo, for a synced echo (0 forgets it).
                       .withNativeFunction ("echoTapTempo", [this] (const auto& args, auto complete)
                       {
                           processorRef.setEchoTapTempo (args.size() > 0 ? juce::jlimit (0.0, 400.0, (double) args[0]) : 0.0);
                           complete ({});
                       })

                       // (action) -> { fixed, notches }. Feedback protection's notches: "get", "clear" (the
                       // ones found while singing) or "clearAll" (the fixed Ring out ones too).
                       .withNativeFunction ("feedbackGuard", [this] (const auto& args, auto complete)
                       {
                           auto* guard = processorRef.getLiveChain().find<fx::modules::FeedbackGuardModule>();
                           if (guard == nullptr)
                           {
                               complete ({});
                               return;
                           }
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String ("get");
                           if (action == "clear" || action == "clearAll")
                               guard->getGuard().clearNotches (action == "clearAll");
                           int fixed = 0, total = 0;
                           for (const auto& notch : guard->getGuard().getNotches())
                           {
                               ++total;
                               fixed += notch.fixed ? 1 : 0;
                           }
                           if (action == "clearAll")
                               fixed = total = 0; // the clear lands with the next block
                           auto* result = new juce::DynamicObject();
                           result->setProperty ("fixed", fixed);
                           result->setProperty ("notches", total);
                           complete (juce::var (result));
                       })

                       .withNativeFunction ("moduleFile", [this] (const auto& args, auto complete)
                       {
                           const auto key = args.size() > 0 ? args[0].toString() : juce::String();
                           const auto action = args.size() > 1 ? args[1].toString() : juce::String ("get");

                           std::optional<fx::ModuleType> type;
                           for (int i = 0; i < fx::numModuleTypes; ++i)
                               if (key == fx::getModuleKey ((fx::ModuleType) i))
                                   type = (fx::ModuleType) i;

                           const auto describe = [this, type] (const juce::String& error, bool cancelled)
                           {
                               const auto file = type.has_value() ? processorRef.getModuleFile (*type) : juce::File();
                               auto* result = new juce::DynamicObject();
                               result->setProperty ("file", file.getFullPathName());
                               result->setProperty ("name", file.getFileName());
                               if (error.isNotEmpty()) result->setProperty ("error", error);
                               if (cancelled) result->setProperty ("cancelled", true);
                               return juce::var (result);
                           };

                           auto* module = type.has_value() ? processorRef.getLiveChain().find (*type) : nullptr;
                           if (module == nullptr || ! module->usesFile())
                           {
                               complete (describe ("This effect doesn't use files.", false));
                               return;
                           }

                           if (action == "clear")
                           {
                               complete (describe (processorRef.setModuleFile (*type, {}), false));
                               return;
                           }

                           if (action != "choose")
                           {
                               complete (describe ({}, false));
                               return;
                           }

                           const auto current = module->getFile();
                           folderChooser = std::make_unique<juce::FileChooser> ("Load an impulse response",
                                                                                current != juce::File() ? current.getParentDirectory()
                                                                                                        : juce::File::getSpecialLocation (juce::File::userDocumentsDirectory),
                                                                                module->getFileWildcard());
                           folderChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                                       [this, describe, type, complete] (const juce::FileChooser& chooser)
                                                       {
                                                           const auto file = chooser.getResult();
                                                           if (! file.existsAsFile())
                                                               complete (describe ({}, true));
                                                           else
                                                               complete (describe (processorRef.setModuleFile (*type, file), false));
                                                       });
                       })

                       // (action) -> the audio setup, for the status strip and the first-run card (standalone app):
                       // { available, device, rate, buffer, latencyMs, effectsMs, cpu, xruns, inputMuted }. "settings" opens the
                       // audio settings, "headphones" unmutes the input (JUCE mutes it until you say you wear headphones).
                       .withNativeFunction ("audioSetup", [this] (const auto& args, auto complete)
                       {
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String();
                           auto* result = new juce::DynamicObject();
                           result->setProperty ("available", false);
                          #if JucePlugin_Build_Standalone
                           if (auto* holder = juce::JUCEApplicationBase::isStandaloneApp() ? juce::StandalonePluginHolder::getInstance() : nullptr)
                           {
                               if (action == "settings")   holder->showAudioSettingsDialog();
                               if (action == "headphones") holder->getMuteInputValue().setValue (false);
                               if (action == "liveInput" && args.size() > 1)
                               {
                                   const auto chosen = juce::jlimit (0, PluginProcessor::maxAppInputs - 1, (int) args[1]);
                                   processorRef.setLiveInput (chosen);
                                   settings.setValue ("liveInput", chosen);
                               }

                               if (action == "midiClock" && args.size() > 1)
                                   setMidiClock (args[1]);
                               result->setProperty ("clock", describeMidiClock (action == "midiClock" || action == "clockDevices"));

                               result->setProperty ("available", true);
                               result->setProperty ("inputMuted", (bool) holder->getMuteInputValue().getValue());
                               // The inputs Live mode can take its mic from, and the one it takes.
                               result->setProperty ("inputs", juce::var (getActiveInputNames()));
                               result->setProperty ("liveInput", processorRef.getLiveInput());
                               result->setProperty ("cpu", holder->deviceManager.getCpuUsage() * 100.0);
                               if (auto* device = holder->deviceManager.getCurrentAudioDevice())
                               {
                                   const auto rate = device->getCurrentSampleRate();
                                   const auto buffer = device->getCurrentBufferSizeSamples();
                                   result->setProperty ("device", device->getName());
                                   result->setProperty ("rate", rate);
                                   result->setProperty ("buffer", buffer);
                                   // Round trip: the interface's own latency both ways plus a buffer each way.
                                   const auto samples = device->getInputLatencyInSamples() + device->getOutputLatencyInSamples() + 2 * buffer;
                                   result->setProperty ("latencyMs", rate > 0.0 ? 1000.0 * samples / rate : 0.0);
                                   // On top of that, what the effects in the monitored path add.
                                   result->setProperty ("effectsMs", rate > 0.0 ? 1000.0 * processorRef.getMonitorLatencySamples() / rate : 0.0);
                                   result->setProperty ("xruns", device->getXRunCount());
                               }
                           }
                          #else
                           juce::ignoreUnused (action, this);
                          #endif
                           complete (juce::var (result));
                       })

                       // (action, name?) -> { undo, redo, preset }: undo for Live mode (LiveHistory).
                       // "undo", "redo", "label" (names the next step), "hold" / "release" (join every change
                       // in between into one named step), "state".
                       .withNativeFunction ("liveHistory", [this] (const auto& args, auto complete)
                       {
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String();
                           auto& history = processorRef.getLiveHistory();
                           if (action == "undo")  history.undo();
                           if (action == "redo")  history.redo();
                           if (action == "label") history.label (args.size() > 1 ? args[1].toString() : juce::String());
                           if (action == "hold")  history.hold (args.size() > 1 ? args[1].toString() : juce::String());
                           if (action == "release") history.release();
                           complete (describeLiveHistory());
                       })

                       // (action, on) -> { muted, dry }. "mute": the panic button; "dry": hear the mic without effects.
                       .withNativeFunction ("liveControl", [this] (const auto& args, auto complete)
                       {
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String();
                           const auto on = args.size() > 1 && (bool) args[1];
                           if (action == "mute") processorRef.outputMuted = on;
                           if (action == "dry")  processorRef.dryCompare = on;

                           auto* state = new juce::DynamicObject();
                           state->setProperty ("muted", processorRef.outputMuted.load());
                           state->setProperty ("dry", processorRef.dryCompare.load());
                           complete (juce::var (state));
                       })

                       // (action, args) -> the looper's state (see describeLooper). Actions: "main" (record /
                       // overdub / end the overdub / play), "stop", "play", "undo", "redo", "clear", "status",
                       // "layer" { layer, gain?, muted? }, "settings" { bpm?, beatsPerBar?, locked?, volume? };
                       // "save" and "sendToDaw" answer with their own result (below).
                       .withNativeFunction ("looper", [this] (const auto& args, auto complete)
                       {
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String();
                           const auto options = args.size() > 1 ? args[1] : juce::var();
                           auto& looper = processorRef.getLooper();
                           using Command = Looper::Command;

                           if (action == "main")  looper.send (Command::main);
                           if (action == "stop")  looper.send (Command::stop);
                           if (action == "play")  looper.send (Command::play);
                           if (action == "undo")  looper.send (Command::undo);
                           if (action == "redo")  looper.send (Command::redo);
                           if (action == "clear") looper.send (Command::clear);

                           if (action == "layer")
                           {
                               const auto layer = (int) options.getProperty ("layer", -1);
                               if (options.hasProperty ("gain"))  looper.setLayerGain (layer, (float) options["gain"]);
                               if (options.hasProperty ("muted")) looper.setLayerMuted (layer, (bool) options["muted"]);
                           }

                           // "save" -> { ok, error, files, folder }: every layer as a WAV in the recordings folder.
                           // "sendToDaw" { repeats } -> { ok, error, tracks }: also puts them on DAW tracks.
                           if (action == "save" || action == "sendToDaw")
                           {
                               const auto toDaw = action == "sendToDaw";
                               auto* result = new juce::DynamicObject();
                               juce::String error;

                               if (toDaw && (daw == nullptr || ! DawBridge::isAvailable()))
                                   error = "The DAW is only in the standalone app.";

                               const auto folder = getRecordingFolder();
                               const auto files = error.isEmpty()
                                                      ? looper.saveLayers (folder, "Loop " + juce::Time::getCurrentTime().formatted ("%Y-%m-%d %H-%M-%S"), error)
                                                      : juce::Array<juce::File>();

                               if (error.isEmpty() && toDaw)
                               {
                                   std::vector<DawBridge::LoopLayer> layers;
                                   for (int i = 0; i < files.size(); ++i)
                                       layers.push_back ({ files[i], juce::Decibels::gainToDecibels (looper.getLayerGain (i), -60.0f), looper.isLayerMuted (i) });

                                   const auto added = daw->addLoopTracks (layers, (double) looper.getLength() / looper.getSampleRate(),
                                                                          (int) options.getProperty ("repeats", 8),
                                                                          looper.isTempoLocked() ? looper.getBpm() : 0.0, looper.getBeatsPerBar());
                                   error = added["error"].toString();
                                   result->setProperty ("tracks", added["tracks"]);
                               }

                               juce::Array<juce::var> paths;
                               for (const auto& file : files)
                                   paths.add (file.getFullPathName());

                               result->setProperty ("ok", error.isEmpty());
                               result->setProperty ("error", error);
                               result->setProperty ("files", paths);
                               result->setProperty ("folder", folder.getFullPathName());
                               complete (juce::var (result));
                               return;
                           }

                           if (action == "settings")
                           {
                               looper.setTempo (options.getProperty ("bpm", looper.getBpm()),
                                                options.getProperty ("beatsPerBar", looper.getBeatsPerBar()));
                               if (options.hasProperty ("locked")) looper.setTempoLocked ((bool) options["locked"]);
                               if (options.hasProperty ("volume")) looper.setVolume (juce::jlimit (0.0f, 2.0f, (float) options["volume"]));
                               saveLooperSettings();
                           }

                           complete (describeLooper (true));
                       })

                       // (action, args) -> { mappings: [{ source, channel, number, target, name }], learning, last }.
                       // Actions: "list", "learn" { target } (the next CC, note or program change is
                       // mapped to it; "midiLearned" follows), "cancel", "remove" { target }, "clear".
                       .withNativeFunction ("midi", [this] (const auto& args, auto complete)
                       {
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String();
                           const auto options = args.size() > 1 ? args[1] : juce::var();
                           auto& map = processorRef.getMidiMap();

                           if (action == "learn")  map.learn (options["target"].toString());
                           if (action == "cancel") map.learn ({});
                           if (action == "remove") map.removeTarget (options["target"].toString());
                           if (action == "clear")  map.clear();

                           complete (describeMidi());
                       })

                       // (action, args) -> the scenes ({ scenes: [{ name }], active, modified, glide, gliding, max }).
                       // Actions: "list", "add" { name? }, "update" { index }, "rename" { index, name },
                       // "remove" { index }, "recall" { index }, "step" { delta }, "glide" { seconds }.
                       .withNativeFunction ("scenes", [this] (const auto& args, auto complete)
                       {
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String();
                           const auto options = args.size() > 1 ? args[1] : juce::var();
                           auto& scenes = processorRef.getScenes();
                           const auto index = (int) options.getProperty ("index", -1);

                           if (action == "add")    scenes.add (options["name"].toString());
                           if (action == "update") scenes.update (index);
                           if (action == "rename") scenes.rename (index, options["name"].toString());
                           if (action == "remove") scenes.remove (index);
                           if (action == "recall") scenes.recall (index);
                           if (action == "step")   scenes.step ((int) options.getProperty ("delta", 1));
                           if (action == "glide")  scenes.setGlideSeconds ((double) options.getProperty ("seconds", 0.5));

                           complete (scenes.describe());
                       })

                       // (action, args) -> the setlist (see Setlist::describe) plus { available, recent, warning,
                       // error }. Actions: "list", "add" { name? }, "update" { index }, "remove" { index },
                       // "move" { index, to }, "info" { index, name?, key?, minor?, tempo?, lyrics?, notes? },
                       // "load" { index }, "step" { delta }, "new", "open", "openRecent" { file }, "save",
                       // "saveAs", "chooseBacking" { index }, "chooseLyrics" { index }. Standalone app only.
                       .withNativeFunction ("setlist", [this] (const auto& args, auto complete)
                       {
                           handleSetlist (args.size() > 0 ? args[0].toString() : juce::String(),
                                          args.size() > 1 ? args[1] : juce::var(), std::move (complete));
                       })

                       // (key) -> the stored string, or "" / (key, value) -> value. Small UI preferences
                       // (favourite presets) kept in the app's settings file.
                       .withNativeFunction ("uiPref", [this] (const auto& args, auto complete)
                       {
                           const auto key = "ui." + (args.size() > 0 ? args[0].toString().retainCharacters ("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") : juce::String());
                           if (args.size() > 1)
                               settings.setValue (key, args[1].toString().substring (0, 20000));
                           complete (settings.getValue (key));
                       })

                       // (action, ...) -> the preset library (src/PresetLibrary.h). Lists: "effects" ->
                       // { kind: [{ name, values }] }, "chains" -> [{ name, effects, live }]. Effect presets:
                       // "saveEffect" (kind, name, values), "deleteEffect" (kind, name), "renameEffect" (kind,
                       // name, newName), "getDefault" (kind) -> values, "setDefault" (kind, values), "clearDefault"
                       // (kind). Live sounds (chains): "saveSound" (name) saves the Live chain, "loadSound" (name)
                       // plays one, "deleteChain" (name), "renameChain" (name, newName). "import" (json): the old
                       // presets from the app's settings, once. Factory chains (src/FactoryChains.h), read-only:
                       // "factoryChains" -> [{ name, folder, description, effects, live, factory }],
                       // "loadFactorySound" (name) plays one in Live. Changes answer { ok, error? }.
                       .withNativeFunction ("library", [this] (const auto& args, auto complete)
                       {
                           auto& library = processorRef.getLibrary();
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String();
                           const auto text = [&args] (int i) { return args.size() > i ? args[i].toString() : juce::String(); };
                           const auto answer = [&complete] (const juce::String& error)
                           {
                               auto* result = new juce::DynamicObject();
                               result->setProperty ("ok", error.isEmpty());
                               if (error.isNotEmpty())
                                   result->setProperty ("error", error);
                               complete (juce::var (result));
                           };

                           if (action == "effects")           complete (library.listEffects());
                           else if (action == "chains")       complete (library.listChains());
                           else if (action == "saveEffect")   answer (library.saveEffect (text (1), text (2), args.size() > 3 ? args[3] : juce::var()));
                           else if (action == "deleteEffect") answer (library.deleteEffect (text (1), text (2)) ? juce::String() : "It's already gone.");
                           else if (action == "renameEffect") answer (library.renameEffect (text (1), text (2), text (3)));
                           else if (action == "getDefault")   complete (library.getDefault (text (1)));
                           else if (action == "setDefault")   answer (library.setDefault (text (1), args.size() > 2 ? args[2] : juce::var()));
                           else if (action == "clearDefault") answer (library.clearDefault (text (1)) ? juce::String() : "There was no default.");
                           else if (action == "saveSound")    answer (library.saveChain (text (1), processorRef.captureLiveChain()));
                           else if (action == "loadSound")
                           {
                               const auto chain = library.loadChain (text (1));
                               if (chain.isValid())
                                   processorRef.applyLiveChain (chain);
                               answer (! chain.isValid() ? "There's no sound called " + text (1) + "."
                                       : PresetLibrary::isLiveChain (chain) ? juce::String()
                                       : "Live plays one of each built-in effect: the rest of this chain was left out.");
                           }
                           else if (action == "factoryChains") complete (factory::listChains());
                           else if (action == "loadFactorySound")
                           {
                               const auto chain = factory::makeInserts (text (1));
                               if (chain.isValid())
                                   processorRef.applyLiveChain (chain);
                               answer (chain.isValid() ? juce::String() : "There's no factory chain called " + text (1) + ".");
                           }
                           else if (action == "deleteChain")  answer (library.deleteChain (text (1)) ? juce::String() : "It's already gone.");
                           else if (action == "renameChain")  answer (library.renameChain (text (1), text (2)));
                           else if (action == "import")       complete (library.importOnce (text (1)));
                           else                               answer ("Unknown library action " + action);
                       })

                       // (index) -> index
                       .withNativeFunction ("loadPreset", [this] (const auto& args, auto complete)
                       {
                           processorRef.setCurrentProgram ((int) args[0]);
                           complete (processorRef.getCurrentProgram());
                       })

                       // -> { folder, includeDry, recording }
                       .withNativeFunction ("getRecorderSettings", [this] (const auto&, auto complete)
                       {
                           complete (describeRecorderSettings());
                       })

                       // (action, options) -> { minutes, seconds, on }. "status" / "settings" { minutes }: how long
                       // Capture keeps (0 = off). "save" { seconds? } writes the newest `seconds` (default: all of it)
                       // as a take: { ok, error, file, dryFile, seconds }, and adds it as a track row.
                       .withNativeFunction ("capture", [this] (const auto& args, auto complete)
                       {
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String();
                           const auto options = args.size() > 1 ? args[1] : juce::var();

                           if (action == "settings" && options.hasProperty ("minutes"))
                           {
                               const auto minutes = juce::jlimit (0.0, 10.0, (double) options["minutes"]);
                               settings.setValue ("capture.minutes", minutes);
                               processorRef.setCaptureSeconds (minutes * 60.0);
                           }

                           if (action != "save")
                           {
                               complete (describeCapture());
                               return;
                           }

                           auto& ring = processorRef.getCapture();
                           const auto wanted = options.hasProperty ("seconds") ? (double) options["seconds"] : 0.0;
                           auto taken = std::make_shared<CaptureRing::Result> (ring.take (wanted > 0.0 ? wanted : 1.0e9));
                           const auto rate = ring.getSampleRate();

                           if (taken->audio.getNumSamples() <= 0)
                           {
                               auto* result = new juce::DynamicObject();
                               result->setProperty ("ok", false);
                               result->setProperty ("error", ring.isOn() ? "Nothing to capture yet." : "Capture is off. Turn it on to keep the last minutes.");
                               complete (juce::var (result));
                               return;
                           }

                           const auto name = "MicFX capture " + juce::Time::getCurrentTime().formatted ("%Y-%m-%d %H-%M-%S");
                           const auto file = getRecordingFolder().getChildFile (name + ".wav").getNonexistentSibling();
                           const auto dryFile = file.getSiblingFile (file.getFileNameWithoutExtension() + " (dry).wav");
                           const auto includeDry = settings.getBoolValue ("recordDry", false);
                           const auto start = taken->startPosition >= 0 ? taken->startPosition - getRoundTripLatency() : 0;
                           juce::Component::SafePointer<PluginEditor> safe (this);

                           // The files can be big: written off the message thread.
                           juce::Thread::launch ([safe, taken, rate, file, dryFile, includeDry, start, complete]
                           {
                               auto error = CaptureRing::writeWav (file, taken->audio, 0, 2, rate);
                               if (error.isEmpty() && includeDry)
                                   error = CaptureRing::writeWav (dryFile, taken->audio, 2, 1, rate);

                               const auto seconds = (double) taken->audio.getNumSamples() / rate;

                               juce::MessageManager::callAsync ([safe, error, file, dryFile, includeDry, start, seconds, complete]
                               {
                                   auto* result = new juce::DynamicObject();
                                   result->setProperty ("ok", error.isEmpty());
                                   result->setProperty ("error", error);

                                   if (error.isEmpty() && safe != nullptr)
                                   {
                                       // A new track row, lined up with the music when it was played to it.
                                       safe->processorRef.getMultitrack().addTake (file, start);
                                       result->setProperty ("file", file.getFullPathName());
                                       result->setProperty ("fileName", file.getFileName());
                                       result->setProperty ("dryFile", includeDry ? dryFile.getFullPathName() : juce::String());
                                       result->setProperty ("seconds", seconds);
                                   }

                                   complete (juce::var (result));
                               });
                           });
                       })

                       // (action, options) -> the computer audio's state (describeComputerAudio). "status";
                       // "set" { on?, source?, level? (dB), inRecordings?, muteOnSpeakers? } (saved for next time,
                       // and the capture restarts when on, source or muting changed).
                       .withNativeFunction ("computerAudio", [this] (const auto& args, auto complete)
                       {
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String();
                           const auto options = args.size() > 1 ? args[1] : juce::var();
                           auto& computer = processorRef.getComputerAudio();

                           if (action == "set")
                           {
                               auto restart = false;

                               if (options.hasProperty ("level"))
                               {
                                   const auto level = juce::jlimit (-60.0f, 12.0f, (float) (double) options["level"]);
                                   settings.setValue ("computerAudio.level", level);
                                   computer.setGainDecibels (level);
                               }

                               if (options.hasProperty ("inRecordings"))
                               {
                                   settings.setValue ("computerAudio.inRecordings", (bool) options["inRecordings"]);
                                   processorRef.computerInRecordings = (bool) options["inRecordings"];
                               }

                               if (options.hasProperty ("muteOnSpeakers"))
                               {
                                   const auto mute = (bool) options["muteOnSpeakers"];
                                   restart = restart || mute != computer.getMuteOnSpeakers();
                                   settings.setValue ("computerAudio.mute", mute);
                                   computer.setMuteOnSpeakers (mute);
                               }

                               if (options.hasProperty ("source"))
                               {
                                   restart = restart || options["source"].toString() != settings.getValue ("computerAudio.source");
                                   settings.setValue ("computerAudio.source", options["source"].toString());
                               }

                               if (options.hasProperty ("on"))
                               {
                                   restart = restart || (bool) options["on"] != computerAudioWanted;
                                   computerAudioWanted = (bool) options["on"];
                               }

                               if (restart)
                                   applyComputerAudio (true);
                           }

                           complete (describeComputerAudio());
                       })

                       // (action, options) -> describeLiveInstruments. "status"; "set" { slot, on?, key?, input?,
                       // channel?, level? } (saved); "preset" { slot, name }; "edit" { slot } opens its window.
                       .withNativeFunction ("liveInstruments", [this] (const auto& args, auto complete)
                       {
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String();
                           const auto options = args.size() > 1 ? args[1] : juce::var();
                           const auto slot = (int) options.getProperty ("slot", -1);
                           auto& instruments = processorRef.getLiveInstruments();

                           if (juce::isPositiveAndBelow (slot, LiveInstruments::numSlots))
                           {
                               if (action == "set")
                               {
                                   auto current = instruments.getSettings (slot);
                                   if (options.hasProperty ("on"))      current.on = (bool) options["on"];
                                   if (options.hasProperty ("input"))   current.input = options["input"].toString();
                                   if (options.hasProperty ("channel")) current.channel = (int) options["channel"];
                                   if (options.hasProperty ("level"))   current.levelDb = (float) (double) options["level"];
                                   if (options.hasProperty ("key") && micfx::inst::findSpec (options["key"].toString()) != nullptr)
                                   {
                                       if (options["key"].toString() != current.key)
                                           liveInstrumentWindows[(size_t) slot].reset(); // the window shows the old one
                                       current.key = options["key"].toString();
                                   }
                                   instruments.setSettings (slot, current);
                                   saveLiveInstrument (slot);
                               }
                               else if (action == "preset")
                               {
                                   instruments.loadPreset (slot, options["name"].toString());
                                   saveLiveInstrument (slot);
                               }
                               else if (action == "edit")
                               {
                                   showLiveInstrumentWindow (slot);
                               }
                           }

                           complete (describeLiveInstruments());
                       })

                       // (includeDry) -> { ok, error }
                       .withNativeFunction ("startRecording", [this] (const auto& args, auto complete)
                       {
                           const auto includeDry = args.size() > 0 && (bool) args[0];
                           settings.setValue ("recordDry", includeDry);

                           const auto error = processorRef.getRecorder().start (getRecordingFolder(), includeDry);

                           // Recording rolls the transport so you sing along with the backing track.
                           if (error.isEmpty())
                               processorRef.getMultitrack().play();

                           auto* result = new juce::DynamicObject();
                           result->setProperty ("ok", error.isEmpty());
                           result->setProperty ("error", error);
                           complete (juce::var (result));
                       })

                       // -> { file, dryFile, seconds, dropped } (the last take; file is "" if none)
                       .withNativeFunction ("stopRecording", [this] (const auto&, auto complete)
                       {
                           // (a take that ended by itself, when the song stopped or jumped, leaves the transport alone)
                           const auto wasRecording = processorRef.getRecorder().isRecording();
                           const auto take = finishTake();
                           if (wasRecording)
                               processorRef.getMultitrack().pause();

                           auto* result = new juce::DynamicObject();
                           result->setProperty ("file", take.file.getFullPathName());
                           result->setProperty ("fileName", take.file.getFileName());
                           result->setProperty ("dryFile", take.dryFile.getFullPathName());
                           result->setProperty ("seconds", take.seconds);
                           result->setProperty ("dropped", take.droppedAudio);
                           result->setProperty ("interrupted", take.interrupted);
                           complete (juce::var (result));
                       })

                       // -> settings as getRecorderSettings, after the user picks a folder (or cancels)
                       .withNativeFunction ("chooseRecordingFolder", [this] (const auto&, auto complete)
                       {
                           folderChooser = std::make_unique<juce::FileChooser> ("Save recordings in…", getRecordingFolder());
                           folderChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                                                       [this, complete] (const juce::FileChooser& chooser)
                                                       {
                                                           if (const auto folder = chooser.getResult(); folder != juce::File{})
                                                               settings.setValue ("recordFolder", folder.getFullPathName());

                                                           complete (describeRecorderSettings());
                                                       });
                       })

                       // (includeDry) -> undefined
                       .withNativeFunction ("setRecordDry", [this] (const auto& args, auto complete)
                       {
                           settings.setValue ("recordDry", args.size() > 0 && (bool) args[0]);
                           complete ({});
                       })

                       // -> undefined; shows the last take in Finder (or the folder if there's none)
                       .withNativeFunction ("revealRecording", [this] (const auto&, auto complete)
                       {
                           const auto file = processorRef.getRecorder().getLastTake().file;
                           (file.existsAsFile() ? file : getRecordingFolder()).revealToUser();
                           complete ({});
                       })

                       // -> [{ id, name, isTake, start, length, gain, muted, peaks, peakSeconds }] (times in seconds)
                       .withNativeFunction ("getTracks", [this] (const auto&, auto complete)
                       {
                           complete (describeTracks());
                       })

                       // -> true if a file was picked; the track arrives with a "tracks" event
                       .withNativeFunction ("loadBackingTrack", [this] (const auto&, auto complete)
                       {
                           folderChooser = std::make_unique<juce::FileChooser> ("Load a backing track",
                                                                                juce::File::getSpecialLocation (juce::File::userMusicDirectory),
                                                                                micfx::audioimport::wildcard());
                           folderChooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                                       [this, complete] (const juce::FileChooser& chooser)
                                                       {
                                                           const auto file = chooser.getResult();

                                                           if (file.existsAsFile())
                                                               processorRef.getMultitrack().loadBackingTrack (file);

                                                           complete (file.existsAsFile());
                                                       });
                       })

                       // () -> { ok, error, tracks }: the sing-along rows (backing track and recordings)
                       // become DAW tracks at their places, in one undo step (standalone app).
                       .withNativeFunction ("singAlongToDaw", [this] (const auto&, auto complete)
                       {
                           if (daw == nullptr || ! DawBridge::isAvailable())
                           {
                               auto* result = new juce::DynamicObject();
                               result->setProperty ("ok", false);
                               result->setProperty ("error", "The DAW is only in the standalone app.");
                               complete (juce::var (result));
                               return;
                           }

                           auto& multitrack = processorRef.getMultitrack();
                           const auto rate = multitrack.getSampleRate();
                           std::vector<DawBridge::SingAlongRow> rows;
                           int recording = 0;
                           for (const auto& track : multitrack.getTracks())
                           {
                               if (! track->file.existsAsFile())
                                   continue; // rendered copies (Practice) have no file
                               rows.push_back ({ track->file,
                                                 track->isTake ? "Recording " + juce::String (++recording) : track->name,
                                                 (double) track->start / rate, (double) track->audio.getNumSamples() / rate,
                                                 juce::Decibels::gainToDecibels (track->gain.load(), -60.0f), track->muted.load() });
                           }
                           const auto result = daw->addSingAlongTracks (rows);

                           // A Practice song goes along with its melody: a guide lane to sing to while recording.
                           if (result.getProperty ("ok", false) && practice != nullptr && ! practice->getBaseSong().isEmpty())
                           {
                               std::vector<daw::Edit::GuideNote> notes;
                               for (const auto& n : practice->getBaseSong().notes)
                                   notes.push_back ({ n.start, n.end, n.pitch });
                               daw->setPracticeGuide (practice->getSongName(), notes);
                           }
                           complete (result);
                       })

                       // (id, { gain?, muted? }) -> undefined
                       .withNativeFunction ("setTrack", [this] (const auto& args, auto complete)
                       {
                           if (args.size() >= 2)
                           {
                               auto& multitrack = processorRef.getMultitrack();
                               const auto id = (int) args[0];

                               if (args[1].hasProperty ("gain"))  multitrack.setTrackGain (id, (float) args[1]["gain"]);
                               if (args[1].hasProperty ("muted")) multitrack.setTrackMuted (id, (bool) args[1]["muted"]);
                           }

                           complete ({});
                       })

                       // () -> { ok, error, key, minor, name, confidence }: the key of the backing
                       // track (the first one that isn't a take), found on a background thread.
                       .withNativeFunction ("detectBackingKey", [this] (const auto&, auto complete)
                       {
                           std::shared_ptr<const Multitrack::Track> backing;
                           for (const auto& track : processorRef.getMultitrack().getTracks())
                               if (! track->isTake) { backing = track; break; }

                           if (backing == nullptr)
                           {
                               auto* result = new juce::DynamicObject();
                               result->setProperty ("ok", false);
                               result->setProperty ("error", "Load a backing track first.");
                               complete (juce::var (result));
                               return;
                           }

                           const auto rate = processorRef.getMultitrack().getSampleRate();
                           juce::Component::SafePointer<PluginEditor> editor (this);

                           juce::Thread::launch ([backing, rate, editor, complete]
                           {
                               auto* result = new juce::DynamicObject();
                               const auto key = analysis::detectKey (backing->audio, rate,
                                                                     [editor] { return editor != nullptr; });
                               result->setProperty ("ok", key.isValid());
                               result->setProperty ("error", key.isValid() ? juce::String() : juce::String ("No clear key in the backing track."));
                               result->setProperty ("key", key.key);
                               result->setProperty ("minor", key.minor);
                               result->setProperty ("name", key.getName());
                               result->setProperty ("confidence", key.confidence);
                               result->setProperty ("track", backing->name);
                               juce::var payload (result);

                               juce::MessageManager::callAsync ([editor, complete, payload]
                               {
                                   if (editor != nullptr)
                                       complete (payload);
                               });
                           });
                       })

                       // (id) -> undefined
                       .withNativeFunction ("removeTrack", [this] (const auto& args, auto complete)
                       {
                           if (args.size() > 0)
                               processorRef.getMultitrack().removeTrack ((int) args[0]);

                           complete ({});
                       })

                       // ("play" | "pause" | "stop" | "seek", seconds?) -> undefined
                       .withNativeFunction ("transport", [this] (const auto& args, auto complete)
                       {
                           auto& multitrack = processorRef.getMultitrack();
                           const auto action = args.size() > 0 ? args[0].toString() : juce::String();

                           if (action == "play")
                           {
                               if (multitrack.getLength() > 0 && multitrack.getPosition() >= multitrack.getLength())
                                   multitrack.seek (0);
                               multitrack.play();
                           }
                           else if (action == "pause")
                           {
                               multitrack.pause();
                           }
                           else if (action == "stop")
                           {
                               multitrack.pause();
                               multitrack.seek (0);
                           }
                           else if (action == "seek" && args.size() > 1)
                           {
                               multitrack.seek ((juce::int64) ((double) args[1] * multitrack.getSampleRate()));
                           }

                           complete ({});
                       })

                       // (message) -> undefined; the UI reports uncaught JavaScript errors here.
                       .withNativeFunction ("logError", [] (const auto& args, auto complete)
                       {
                           juce::Logger::writeToLog ("[MicFX UI] " + args[0].toString());
                           complete ({});
                       });

    // One relay per parameter, named after its ID. Relays have to be registered
    // with the options before the WebView is created.
    for (auto* parameter : processorRef.getParameters())
    {
        const auto id = dynamic_cast<juce::RangedAudioParameter&> (*parameter).getParameterID();

        if (dynamic_cast<juce::AudioParameterBool*> (parameter) != nullptr)
            options = options.withOptionsFrom (*toggleRelays.emplace_back (std::make_unique<juce::WebToggleButtonRelay> (id)));
        else if (dynamic_cast<juce::AudioParameterChoice*> (parameter) != nullptr)
            options = options.withOptionsFrom (*comboRelays.emplace_back (std::make_unique<juce::WebComboBoxRelay> (id)));
        else
            options = options.withOptionsFrom (*sliderRelays.emplace_back (std::make_unique<juce::WebSliderRelay> (id)));
    }

    return options;
}

Recorder::Take PluginEditor::finishTake()
{
    const auto take = processorRef.getRecorder().stop();

    // Each new take gets its own row, moved earlier by the audio round trip
    // so it lines up with the music you heard while singing.
    if (take.file.existsAsFile() && take.file != lastTakeOnTimeline && take.seconds > 0.0)
    {
        lastTakeOnTimeline = take.file;
        processorRef.getMultitrack().addTake (take.file, take.timelineStart - getRoundTripLatency());
    }

    return take;
}

void PluginEditor::resized()
{
    webView->setBounds (getLocalBounds());
}

juce::var PluginEditor::describeLiveHistory()
{
    auto& history = processorRef.getLiveHistory();
    auto* state = new juce::DynamicObject();
    state->setProperty ("undo", history.getUndoName());
    state->setProperty ("redo", history.getRedoName());
    state->setProperty ("preset", processorRef.getCurrentProgram());
    return juce::var (state);
}

void PluginEditor::openHelp (const juce::String& what)
{
    static constexpr const char* repo = "https://github.com/angelcandas/local-mic-effects";

    if (what == "whatsNew")
    {
        juce::URL (juce::String (repo) + "/commits/main").launchInDefaultBrowser();
        return;
    }

   #ifdef MICFX_SOURCE_DIR
    const auto pdf = juce::File (MICFX_SOURCE_DIR).getChildFile ("docs/manual/user-manual.pdf");
    if (pdf.existsAsFile() && pdf.startAsProcess())
        return;
   #endif
    juce::URL (juce::String (repo) + "/blob/main/docs/manual/user-manual.md").launchInDefaultBrowser();
}

void PluginEditor::sendMenuCommand (const juce::String& action)
{
    webView->emitEventIfBrowserIsVisible ("appMenu", action);
}

juce::ResizableWindow* PluginEditor::getAppWindow() const
{
    if (processorRef.wrapperType != juce::AudioProcessor::wrapperType_Standalone)
        return nullptr;

    return findParentComponentOfClass<juce::ResizableWindow>();
}

void PluginEditor::toggleFullScreen()
{
    if (auto* window = getAppWindow())
        window->setFullScreen (! window->isFullScreen());
}

juce::var PluginEditor::describeWindow() const
{
    auto* window = getAppWindow();
    auto* result = new juce::DynamicObject();
    result->setProperty ("available", window != nullptr);
    result->setProperty ("fullScreen", window != nullptr && window->isFullScreen());
    return juce::var (result);
}

void PluginEditor::timerCallback()
{
    pumpMidiClock();
    if (daw != nullptr)
        daw->tick();
    if (practice != nullptr && ! processorRef.isDawMode())
        practice->tick();
    processorRef.getSoundCheck().tick();

    // The title bar button or the system can change full screen too; keep the page's button in step.
    if (auto* window = getAppWindow(); window != nullptr && window->isFullScreen() != lastFullScreen)
    {
        lastFullScreen = window->isFullScreen();
        webView->emitEventIfBrowserIsVisible ("window", describeWindow());
    }

    // A preset, a setlist song or the host can reorder the Live chain; the page follows.
    if (! processorRef.isDawMode())
        if (const auto order = processorRef.getChainOrder().joinIntoString (","); order != lastChainOrder)
        {
            lastChainOrder = order;
            webView->emitEventIfBrowserIsVisible ("chainOrder", order);
        }

    const auto& pitch = processorRef.getPitchEngine();

    auto* status = new juce::DynamicObject();
    status->setProperty ("input",  toDecibels (processorRef.inputPeak));
    status->setProperty ("output", toDecibels (processorRef.outputPeak));
    status->setProperty ("note",   pitch.detectedNote.load());
    status->setProperty ("target", pitch.tunedNote.load());

    // The harmonizer: the chord it follows ("" for none) and each voice's note (-1 = silent).
    status->setProperty ("chord", processorRef.getHarmonyChord().getName());
    juce::Array<juce::var> voices;
    for (const auto& note : pitch.voiceNotes)
        voices.add (note.load());
    status->setProperty ("voices", voices);
    status->setProperty ("preset", processorRef.currentPreset.load());

    // Live readings for the effect cards that are on, by module key (Live mode only).
    if (! processorRef.isDawMode())
    {
        auto* effects = new juce::DynamicObject();
        auto& chain = processorRef.getLiveChain();

        for (int i = 0; i < chain.size(); ++i)
            if (auto meter = fx::describeMeter (chain[i], spectrumAnalyser); ! meter.isVoid())
                effects->setProperty (fx::getModuleKey (chain[i].getType()), meter);

        status->setProperty ("fx", juce::var (effects));
    }

    // The scenes (which is active, and whether the sound has moved away from it), 5 times a second.
    if (! processorRef.isDawMode() && looperTicks % 6 == 3)
        status->setProperty ("scenes", processorRef.getScenes().describe());

    // The looper, with its layers' waveforms 5 times a second while it has a loop.
    if (! processorRef.isDawMode())
        status->setProperty ("looper", describeLooper (++looperTicks % 6 == 0
                                                       && processorRef.getLooper().getState() != Looper::State::empty));

    // MIDI: the last message (for the activity light) and the panic mute, which a pedal can flip.
    auto* midi = new juce::DynamicObject();
    midi->setProperty ("count", processorRef.getMidiMap().getEventCount());
    midi->setProperty ("last", processorRef.getMidiMap().getLastEvent());
    midi->setProperty ("learning", processorRef.getMidiMap().getLearnTarget());
    status->setProperty ("midi", juce::var (midi));
    status->setProperty ("muted", processorRef.outputMuted.load());

    // A take ends when the song stops or the playhead moves: close it and put it on its row now.
    if (processorRef.getRecorder().wasInterrupted())
        finishTake();

    const auto& recorder = processorRef.getRecorder();
    status->setProperty ("recording", recorder.isRecording() ? recorder.getSeconds() : -1.0);
    status->setProperty ("capture", processorRef.getCapture().isOn() ? processorRef.getCapture().getAvailableSeconds() : -1.0);

    auto& multitrack = processorRef.getMultitrack();
    const auto rate = multitrack.getSampleRate();

    // Playback stops at the end of the song, unless you're still recording.
    if (multitrack.isPlaying() && ! recorder.isRecording()
        && multitrack.getLength() > 0 && multitrack.getPosition() >= multitrack.getLength())
        multitrack.pause();

    auto* transport = new juce::DynamicObject();
    transport->setProperty ("position", (double) multitrack.getPosition() / rate);
    transport->setProperty ("length", (double) multitrack.getLength() / rate);
    transport->setProperty ("playing", multitrack.isPlaying());
    transport->setProperty ("loading", multitrack.getNumLoading());
    status->setProperty ("transport", juce::var (transport));

    // The computer audio: paused in the DAW (a muting tap would silence the apps there), its
    // takes' delay kept to the round trip, and its level for the meter.
    {
        auto& computer = processorRef.getComputerAudio();
        if (computerAudioWanted && computer.isOn() == processorRef.isDawMode())
            applyComputerAudio (false);
        if (computer.isOn())
        {
            computer.setRecordDelay ((int) getRoundTripLatency());
            auto* reading = new juce::DynamicObject();
            reading->setProperty ("peak", computer.getPeak());
            reading->setProperty ("receiving", computer.isReceiving());
            status->setProperty ("computer", juce::var (reading));
        }
    }

    // The Live instruments' levels and note activity.
    if (! processorRef.isDawMode())
    {
        auto& instruments = processorRef.getLiveInstruments();
        juce::Array<juce::var> readings;
        for (int slot = 0; slot < LiveInstruments::numSlots; ++slot)
        {
            auto* reading = new juce::DynamicObject();
            reading->setProperty ("peak", instruments.getPeak (slot));
            reading->setProperty ("active", instruments.takeActivity (slot));
            readings.add (juce::var (reading));
        }
        status->setProperty ("instruments", readings);
    }

    webView->emitEventIfBrowserIsVisible ("meters", juce::var (status));
}

juce::var PluginEditor::describeLooper (bool withOverview)
{
    const auto& looper = processorRef.getLooper();
    const auto rate = looper.getSampleRate();
    const auto layers = looper.getNumLayers();

    auto* result = new juce::DynamicObject();
    result->setProperty ("state", Looper::getStateName (looper.getState()));
    result->setProperty ("layers", layers);
    result->setProperty ("redo", looper.getNumRedoLayers());
    result->setProperty ("maxLayers", Looper::maxLayers);
    result->setProperty ("length", (double) looper.getLength() / rate);
    result->setProperty ("position", (double) looper.getPosition() / rate);
    result->setProperty ("closing", (double) looper.getClosingTarget() / rate);
    result->setProperty ("maxSeconds", Looper::maxSeconds);
    result->setProperty ("bpm", looper.getBpm());
    result->setProperty ("beatsPerBar", looper.getBeatsPerBar());
    result->setProperty ("locked", looper.isTempoLocked());
    result->setProperty ("volume", (double) looper.getVolume());

    juce::Array<juce::var> gains, mutes;
    for (int i = 0; i < Looper::maxLayers; ++i)
    {
        gains.add ((double) looper.getLayerGain (i));
        mutes.add (looper.isLayerMuted (i));
    }
    result->setProperty ("gains", gains);
    result->setProperty ("mutes", mutes);

    if (withOverview)
    {
        juce::Array<juce::var> overviews;
        for (int i = 0; i < layers; ++i)
        {
            juce::Array<juce::var> peaks;
            for (auto peak : looper.getOverview (i, 96))
                peaks.add (std::round (peak * 1000.0f) / 1000.0f);
            overviews.add (peaks);
        }
        result->setProperty ("overviews", overviews);
    }

    return juce::var (result);
}

juce::var PluginEditor::describeSetlist (const juce::String& warning, const juce::String& error)
{
    auto result = processorRef.getSetlist().describe();
    auto* object = result.getDynamicObject();
    object->setProperty ("available", juce::JUCEApplicationBase::isStandaloneApp());
    object->setProperty ("warning", warning);
    object->setProperty ("error", error);

    juce::Array<juce::var> recent;
    for (const auto& path : juce::StringArray::fromLines (settings.getValue ("setlist.recent")))
        if (juce::File::isAbsolutePath (path) && juce::File (path).existsAsFile())
            recent.add (path);
    object->setProperty ("recent", recent);
    return result;
}

void PluginEditor::rememberSetlist (const juce::File& file)
{
    auto recent = juce::StringArray::fromLines (settings.getValue ("setlist.recent"));
    recent.removeString (file.getFullPathName());
    recent.insert (0, file.getFullPathName());
    recent.removeEmptyStrings();
    while (recent.size() > 8)
        recent.remove (recent.size() - 1);
    settings.setValue ("setlist.recent", recent.joinIntoString ("\n"));
}

void PluginEditor::handleSetlist (const juce::String& action, const juce::var& options, std::function<void (juce::var)> complete)
{
    auto& setlist = processorRef.getSetlist();
    const auto index = (int) options.getProperty ("index", -1);
    juce::String warning, error;

    if (! juce::JUCEApplicationBase::isStandaloneApp())
    {
        complete (describeSetlist ({}, "Setlists are in the standalone app."));
        return;
    }

    using Flags = juce::FileBrowserComponent::FileChooserFlags;
    const auto choose = [this, complete] (const juce::String& title, const juce::File& start, const juce::String& patterns, int flags,
                                          std::function<juce::String (const juce::File&)> onPicked)
    {
        folderChooser = std::make_unique<juce::FileChooser> (title, start, patterns);
        folderChooser->launchAsync (flags, [this, complete, onPicked] (const juce::FileChooser& chooser)
        {
            const auto picked = chooser.getResult();
            const auto message = picked != juce::File() ? onPicked (picked) : juce::String();
            complete (describeSetlist ({}, message));
        });
    };

    const auto defaultFolder = setlist.getFile() != juce::File() ? setlist.getFile().getParentDirectory()
                                                                 : juce::File::getSpecialLocation (juce::File::userDocumentsDirectory);

    if (action == "add")    setlist.addSong (options["name"].toString());
    if (action == "update") setlist.updateSong (index);
    if (action == "remove") setlist.removeSong (index);
    if (action == "move")   setlist.moveSong (index, (int) options.getProperty ("to", index));
    if (action == "info")   setlist.setSongInfo (index, options);
    // A song change replaces the backing track, so it waits while a take is recording.
    if ((action == "load" || action == "step") && processorRef.getRecorder().isRecording())
    {
        complete (describeSetlist ({}, "Stop recording before changing songs."));
        return;
    }

    if (action == "load")   setlist.loadSong (index, warning);
    if (action == "step")   setlist.step ((int) options.getProperty ("delta", 1), warning);
    if (action == "new")    setlist.clear();

    if (action == "openRecent")
    {
        const juce::File file (options["file"].toString());
        error = setlist.open (file);
        if (error.isEmpty())
            rememberSetlist (file);
    }

    if (action == "save" && setlist.getFile() != juce::File())
    {
        error = setlist.save (setlist.getFile());
    }
    else if (action == "save" || action == "saveAs")
    {
        choose ("Save the setlist", defaultFolder.getChildFile (setlist.getName() + ".micfxset"), "*.micfxset",
                Flags::saveMode | Flags::canSelectFiles | Flags::warnAboutOverwriting,
                [this] (const juce::File& picked)
                {
                    const auto file = picked.withFileExtension ("micfxset");
                    const auto message = processorRef.getSetlist().save (file);
                    if (message.isEmpty())
                        rememberSetlist (file);
                    return message;
                });
        return;
    }

    if (action == "open")
    {
        choose ("Open a setlist", defaultFolder, "*.micfxset", Flags::openMode | Flags::canSelectFiles,
                [this] (const juce::File& picked)
                {
                    const auto message = processorRef.getSetlist().open (picked);
                    if (message.isEmpty())
                        rememberSetlist (picked);
                    return message;
                });
        return;
    }

    if (action == "chooseBacking")
    {
        choose ("The song's backing track", juce::File::getSpecialLocation (juce::File::userMusicDirectory),
                micfx::audioimport::wildcard(), Flags::openMode | Flags::canSelectFiles,
                [this, index] (const juce::File& picked)
                {
                    auto* fields = new juce::DynamicObject();
                    fields->setProperty ("backing", picked.getFullPathName());
                    processorRef.getSetlist().setSongInfo (index, juce::var (fields));
                    return juce::String();
                });
        return;
    }

    if (action == "chooseLyrics")
    {
        choose ("The song's lyrics (plain text, or .lrc with times)", defaultFolder, "*.txt;*.lrc",
                Flags::openMode | Flags::canSelectFiles,
                [this, index] (const juce::File& picked)
                {
                    if (picked.getSize() > 200000)
                        return juce::String ("That file is too big for lyrics.");
                    auto* fields = new juce::DynamicObject();
                    fields->setProperty ("lyrics", picked.loadFileAsString());
                    processorRef.getSetlist().setSongInfo (index, juce::var (fields));
                    return juce::String();
                });
        return;
    }

    complete (describeSetlist (warning, error));
}

juce::var PluginEditor::describeMidi()
{
    const auto& map = processorRef.getMidiMap();
    auto* result = new juce::DynamicObject();
    result->setProperty ("mappings", map.toVar());
    result->setProperty ("learning", map.getLearnTarget());
    result->setProperty ("last", map.getLastEvent());
    return juce::var (result);
}

void PluginEditor::saveLooperSettings()
{
    const auto& looper = processorRef.getLooper();
    settings.setValue ("looper.bpm", looper.getBpm());
    settings.setValue ("looper.beatsPerBar", looper.getBeatsPerBar());
    settings.setValue ("looper.locked", looper.isTempoLocked());
    settings.setValue ("looper.volume", (double) looper.getVolume());
}

juce::var PluginEditor::describeTracks()
{
    const auto& multitrack = processorRef.getMultitrack();
    const auto rate = multitrack.getSampleRate();
    juce::Array<juce::var> list;

    for (const auto& track : multitrack.getTracks())
    {
        if (track->name.endsWith (" (new key)"))
            continue; // Practice's better-sounding copy of the song in another key: not a row of its own
        auto* entry = new juce::DynamicObject();
        entry->setProperty ("id", track->id);
        entry->setProperty ("name", track->name);
        entry->setProperty ("file", track->file.getFullPathName());
        entry->setProperty ("isTake", track->isTake);
        entry->setProperty ("start", (double) track->start / rate);
        // (a song track in another speed is longer or shorter on the timeline)
        const auto stretch = track->stretched.load() ? 1.0 / multitrack.getSongSpeed() : 1.0;
        entry->setProperty ("length", (double) track->audio.getNumSamples() / rate * stretch);
        entry->setProperty ("gain", track->gain.load());
        entry->setProperty ("muted", track->muted.load());
        entry->setProperty ("peakSeconds", Multitrack::peakSeconds * stretch);

        juce::Array<juce::var> peaks;
        peaks.ensureStorageAllocated (track->peaks.size());
        for (auto peak : track->peaks)
            peaks.add (std::round (peak * 1000.0f) / 1000.0f); // keeps the JSON small
        entry->setProperty ("peaks", peaks);

        list.add (juce::var (entry));
    }

    return list;
}

juce::int64 PluginEditor::getRoundTripLatency()
{
    return processorRef.getLatencySamples() + getDeviceLatency();
}

juce::int64 PluginEditor::getDeviceLatency()
{
    juce::int64 latency = 0;

   #if JucePlugin_Build_Standalone
    // In the app, add the audio interface's own input + output latency. In a DAW the
    // host compensates for its side.
    if (juce::JUCEApplicationBase::isStandaloneApp())
        if (auto* holder = juce::StandalonePluginHolder::getInstance())
            if (auto* device = holder->deviceManager.getCurrentAudioDevice())
                latency += device->getInputLatencyInSamples() + device->getOutputLatencyInSamples();
   #endif

    return latency;
}

juce::int64 PluginEditor::getOutputLatency()
{
   #if JucePlugin_Build_Standalone
    if (juce::JUCEApplicationBase::isStandaloneApp())
        if (auto* holder = juce::StandalonePluginHolder::getInstance())
            if (auto* device = holder->deviceManager.getCurrentAudioDevice())
                return device->getOutputLatencyInSamples();
   #endif
    return 0;
}

juce::File PluginEditor::getRecordingFolder()
{
    const auto saved = settings.getValue ("recordFolder");
    return juce::File::isAbsolutePath (saved) ? juce::File (saved) : Recorder::getDefaultFolder();
}

juce::var PluginEditor::describeCapture()
{
    auto& ring = processorRef.getCapture();
    auto* result = new juce::DynamicObject();
    result->setProperty ("minutes", processorRef.getCaptureSeconds() / 60.0);
    result->setProperty ("seconds", ring.getAvailableSeconds());
    result->setProperty ("on", ring.isOn());
    return juce::var (result);
}

namespace
{
    // A Live instrument's own window. Keeps the instrument alive while it's open; saves its
    // sound when it closes.
    class LiveInstrumentWindow final : public juce::DocumentWindow
    {
    public:
        LiveInstrumentWindow (std::shared_ptr<juce::AudioProcessor> instrumentToShow, std::function<void()> onClose)
            : DocumentWindow (instrumentToShow->getName(), juce::Colours::black, juce::DocumentWindow::closeButton),
              instrument (std::move (instrumentToShow)), closed (std::move (onClose))
        {
            setUsingNativeTitleBar (true);
            auto* editor = instrument->hasEditor() ? instrument->createEditorAndMakeActive() : nullptr;
            if (editor == nullptr)
                editor = new juce::GenericAudioProcessorEditor (*instrument);
            setContentOwned (editor, true);
            setResizable (editor->isResizable(), false);
            centreWithSize (getWidth(), getHeight());
            setVisible (true);
            toFront (true);
        }

        ~LiveInstrumentWindow() override { clearContentComponent(); } // the editor goes before the instrument

        void closeButtonPressed() override
        {
            // closed() deletes this window.
            juce::MessageManager::callAsync ([callback = closed] { callback(); });
        }

    private:
        std::shared_ptr<juce::AudioProcessor> instrument;
        std::function<void()> closed;
    };
}

void PluginEditor::showLiveInstrumentWindow (int slot)
{
    auto& window = liveInstrumentWindows[(size_t) slot];
    if (window != nullptr)
    {
        window->toFront (true);
        return;
    }

    auto instrument = processorRef.getLiveInstruments().getInstrument (slot);
    if (instrument == nullptr)
        return;

    juce::Component::SafePointer<PluginEditor> safe (this);
    window = std::make_unique<LiveInstrumentWindow> (instrument, [safe, slot]
    {
        if (safe != nullptr)
        {
            safe->saveLiveInstrument (slot);
            safe->liveInstrumentWindows[(size_t) slot].reset();
            safe->webView->emitEventIfBrowserIsVisible ("liveInstruments", safe->describeLiveInstruments());
        }
    });
}

void PluginEditor::saveLiveInstrument (int slot)
{
    auto& instruments = processorRef.getLiveInstruments();
    const auto current = instruments.getSettings (slot);
    auto* saved = new juce::DynamicObject();
    saved->setProperty ("on", current.on);
    saved->setProperty ("key", current.key);
    saved->setProperty ("input", current.input);
    saved->setProperty ("channel", current.channel);
    saved->setProperty ("level", current.levelDb);
    saved->setProperty ("state", instruments.getState (slot).toBase64Encoding());
    settings.setValue ("liveInstruments." + juce::String (slot), juce::JSON::toString (juce::var (saved), true));
}

void PluginEditor::restoreLiveInstruments()
{
    auto& instruments = processorRef.getLiveInstruments();
    for (int slot = 0; slot < LiveInstruments::numSlots; ++slot)
    {
        if (instruments.getInstrument (slot) != nullptr)
            continue; // already set up (the editor was opened before)

        const auto saved = juce::JSON::parse (settings.getValue ("liveInstruments." + juce::String (slot)));
        if (! saved.isObject())
            continue;

        auto current = instruments.getSettings (slot);
        current.on = (bool) saved["on"];
        if (micfx::inst::findSpec (saved["key"].toString()) != nullptr)
            current.key = saved["key"].toString();
        current.input = saved.getProperty ("input", LiveInstruments::anyInput).toString();
        current.channel = (int) saved.getProperty ("channel", current.channel);
        current.levelDb = (float) (double) saved.getProperty ("level", 0.0);

        juce::MemoryBlock state;
        state.fromBase64Encoding (saved["state"].toString());
        instruments.setSettings (slot, current, state);
    }
}

juce::var PluginEditor::describeLiveInstruments()
{
    auto& instruments = processorRef.getLiveInstruments();
    auto* result = new juce::DynamicObject();

    juce::Array<juce::var> slots;
    for (int slot = 0; slot < LiveInstruments::numSlots; ++slot)
    {
        const auto current = instruments.getSettings (slot);
        auto* item = new juce::DynamicObject();
        item->setProperty ("on", current.on);
        item->setProperty ("key", current.key);
        item->setProperty ("preset", instruments.getPresetName (slot));
        item->setProperty ("input", current.input);
        item->setProperty ("channel", current.channel);
        item->setProperty ("level", current.levelDb);
        item->setProperty ("windowOpen", liveInstrumentWindows[(size_t) slot] != nullptr);
        slots.add (juce::var (item));
    }

    juce::Array<juce::var> list;
    for (const auto* spec : micfx::inst::getAllSpecs())
    {
        auto* item = new juce::DynamicObject();
        item->setProperty ("key", spec->key);
        item->setProperty ("name", spec->name);
        item->setProperty ("category", spec->category);
        juce::Array<juce::var> presets;
        for (const auto& preset : spec->presets)
            presets.add (preset.name);
        item->setProperty ("presets", presets);
        list.add (juce::var (item));
    }

    juce::Array<juce::var> inputs;
    for (const auto& device : juce::MidiInput::getAvailableDevices())
    {
        auto* item = new juce::DynamicObject();
        item->setProperty ("id", device.identifier);
        item->setProperty ("name", device.name);
        inputs.add (juce::var (item));
    }

    result->setProperty ("slots", slots);
    result->setProperty ("instruments", list);
    result->setProperty ("inputs", inputs);
    result->setProperty ("deviceInputs", juce::JUCEApplicationBase::isStandaloneApp());
    return juce::var (result);
}

//==============================================================================
void PluginEditor::restoreMidiClock()
{
    if (! juce::JUCEApplicationBase::isStandaloneApp())
        return;

    auto& clock = processorRef.getMidiClock();
    clock.sender.setWhileStopped (settings.getBoolValue ("midiClock.whileStopped", true));
    clock.setOffsetMs (settings.getDoubleValue ("midiClock.offsetMs", 0.0));

    // A device that isn't plugged in keeps its setting; the window says it couldn't open.
    if (const auto out = settings.getValue ("midiClock.send"); out.isNotEmpty())
        midiClockError = clock.output.open (out);

    if (const auto in = settings.getValue ("midiClock.follow"); in.isNotEmpty())
    {
       #if JucePlugin_Build_Standalone
        if (auto* holder = juce::StandalonePluginHolder::getInstance())
            holder->deviceManager.setMidiInputDeviceEnabled (in, true);
       #endif
        clock.setFollowSource (in);
    }
}

void PluginEditor::setMidiClock (const juce::var& options)
{
    auto& clock = processorRef.getMidiClock();

    if (options.hasProperty ("send"))
    {
        const auto id = options["send"].toString();
        midiClockError = clock.output.open (id);
        settings.setValue ("midiClock.send", id);
    }

    if (options.hasProperty ("follow"))
    {
        const auto id = options["follow"].toString();
       #if JucePlugin_Build_Standalone
        // The clock comes through the app's MIDI inputs: the one followed has to be on.
        if (auto* holder = juce::StandalonePluginHolder::getInstance(); holder != nullptr && id.isNotEmpty())
            holder->deviceManager.setMidiInputDeviceEnabled (id, true);
       #endif
        clock.setFollowSource (id);
        settings.setValue ("midiClock.follow", id);
    }

    if (options.hasProperty ("whileStopped"))
    {
        clock.sender.setWhileStopped ((bool) options["whileStopped"]);
        settings.setValue ("midiClock.whileStopped", (bool) options["whileStopped"]);
    }

    if (options.hasProperty ("offsetMs"))
    {
        clock.setOffsetMs ((double) options["offsetMs"]);
        settings.setValue ("midiClock.offsetMs", clock.getOffsetMs());
    }
}

juce::var PluginEditor::describeMidiClock (bool withDevices)
{
    auto& clock = processorRef.getMidiClock();
    auto* result = new juce::DynamicObject();
    result->setProperty ("send", settings.getValue ("midiClock.send"));
    result->setProperty ("sending", clock.output.isOpen());
    result->setProperty ("follow", clock.getFollowSource());
    result->setProperty ("followBpm", clock.getFollowedBpm());
    result->setProperty ("followRunning", clock.isFollowing() && clock.follower.isRunning());
    result->setProperty ("whileStopped", clock.sender.getWhileStopped());
    result->setProperty ("offsetMs", clock.getOffsetMs());
    result->setProperty ("error", midiClockError);

    if (withDevices)
    {
        const auto list = [] (const juce::Array<juce::MidiDeviceInfo>& devices)
        {
            juce::Array<juce::var> items;
            for (const auto& device : devices)
            {
                auto* item = new juce::DynamicObject();
                item->setProperty ("id", device.identifier);
                item->setProperty ("name", device.name);
                items.add (juce::var (item));
            }
            return items;
        };

        // Our own virtual output isn't one to send to (or follow) itself.
        auto outputs = juce::MidiOutput::getAvailableDevices();
        auto inputs = juce::MidiInput::getAvailableDevices();
        const auto isOurs = [] (const juce::MidiDeviceInfo& d) { return d.name.contains (midiclock::Output::virtualName); };
        outputs.removeIf (isOurs);
        inputs.removeIf (isOurs);
        result->setProperty ("outputs", list (outputs));
        result->setProperty ("inputs", list (inputs));
        result->setProperty ("canVirtual", midiclock::Output::canMakeVirtual());
    }
    return juce::var (result);
}

void PluginEditor::pumpMidiClock()
{
    auto& clock = processorRef.getMidiClock();

   #if JucePlugin_Build_Standalone
    // The clock's messages go out when the samples they belong to are heard.
    if (clock.output.isOpen() && juce::JUCEApplicationBase::isStandaloneApp())
        if (auto* holder = juce::StandalonePluginHolder::getInstance())
            if (auto* device = holder->deviceManager.getCurrentAudioDevice())
                if (const auto rate = device->getCurrentSampleRate(); rate > 0.0)
                    clock.setLatencyMs (1000.0 * (device->getOutputLatencyInSamples() + device->getCurrentBufferSizeSamples()) / rate);
   #endif

    // The followed clock's transport plays the DAW song (not while recording, and Live mode
    // has no song: the clock only sets its tempo).
    auto& engine = processorRef.getDawEngine();
    midiclock::Follower::Event event;
    while (clock.follower.popEvent (event))
    {
        if (! processorRef.isDawMode() || engine.isRecording())
            continue;

        using Type = midiclock::Follower::Event::Type;
        switch (event.type)
        {
            case Type::start:    engine.seek (0); engine.play(); break;
            case Type::resume:   engine.play(); break;
            case Type::stop:     engine.stop(); break;
            case Type::position:
                engine.seek ((juce::int64) std::llround (processorRef.getDawEdit().getTempoMap().toSeconds (event.sixteenths / 4.0)
                                                         * engine.getSampleRate()));
                break;
        }
    }

    // The looper's bars follow the clock's tempo.
    if (const auto bpm = clock.getFollowedBpm(); bpm > 0.0)
        if (auto& looper = processorRef.getLooper(); std::abs (looper.getBpm() - bpm) > 0.05)
            looper.setTempo (bpm, looper.getBeatsPerBar());
}

void PluginEditor::applyComputerAudio (bool restart)
{
    auto& computer = processorRef.getComputerAudio();
    const auto wanted = computerAudioWanted && ! processorRef.isDawMode();

    if (! wanted)
    {
        computer.stop();
        if (! computerAudioWanted)
            computerAudioError = {};
        return;
    }

    if (computer.isOn() && ! restart)
        return;

    juce::AudioIODeviceType* type = nullptr;
    juce::String outputDevice;
   #if JucePlugin_Build_Standalone
    if (auto* holder = juce::JUCEApplicationBase::isStandaloneApp() ? juce::StandalonePluginHolder::getInstance() : nullptr)
    {
        type = holder->deviceManager.getCurrentDeviceTypeObject();
        outputDevice = holder->deviceManager.getAudioDeviceSetup().outputDeviceName;
    }
   #endif

    auto source = settings.getValue ("computerAudio.source");
    if (source.isEmpty())
        source = ComputerAudio::isSystemCaptureAvailable() ? juce::String (ComputerAudio::systemSource) : juce::String();

    computer.setRecordDelay ((int) getRoundTripLatency());
    computerAudioError = source.isEmpty() ? juce::String ("Pick where the computer's sound comes from.")
                                          : computer.start (source, type, outputDevice);
    if (computerAudioError.isNotEmpty())
        computerAudioWanted = false;
}

juce::var PluginEditor::describeComputerAudio()
{
    auto& computer = processorRef.getComputerAudio();
    auto* result = new juce::DynamicObject();

    juce::AudioIODeviceType* type = nullptr;
    juce::String inputDevice;
    auto available = false;
   #if JucePlugin_Build_Standalone
    if (auto* holder = juce::JUCEApplicationBase::isStandaloneApp() ? juce::StandalonePluginHolder::getInstance() : nullptr)
    {
        available = true;
        type = holder->deviceManager.getCurrentDeviceTypeObject();
        inputDevice = holder->deviceManager.getAudioDeviceSetup().inputDeviceName;
    }
   #endif

    juce::Array<juce::var> sources;
    for (const auto& source : ComputerAudio::listSources (type, inputDevice))
    {
        auto* item = new juce::DynamicObject();
        item->setProperty ("id", source.id);
        item->setProperty ("name", source.name);
        sources.add (juce::var (item));
    }

    auto source = settings.getValue ("computerAudio.source");
    if (source.isEmpty() && ComputerAudio::isSystemCaptureAvailable())
        source = ComputerAudio::systemSource;

    result->setProperty ("available", available);
    result->setProperty ("on", computerAudioWanted);
    result->setProperty ("running", computer.isOn());
    result->setProperty ("source", source);
    result->setProperty ("sources", sources);
    result->setProperty ("system", ComputerAudio::isSystemCaptureAvailable());
    result->setProperty ("level", computer.getGainDecibels());
    result->setProperty ("inRecordings", processorRef.computerInRecordings.load());
    result->setProperty ("muteOnSpeakers", computer.getMuteOnSpeakers());
    result->setProperty ("error", computerAudioError);
    return juce::var (result);
}

juce::var PluginEditor::describeRecorderSettings()
{
    auto* result = new juce::DynamicObject();
    result->setProperty ("folder", getRecordingFolder().getFullPathName());
    result->setProperty ("includeDry", settings.getBoolValue ("recordDry", false));
    result->setProperty ("recording", processorRef.getRecorder().isRecording());
    return juce::var (result);
}

//==============================================================================
std::optional<juce::WebBrowserComponent::Resource> PluginEditor::getResource (const juce::String& url)
{
    // Embedded files are looked up by file name only (juce_add_binary_data flattens
    // folders), so "/juce/index.js" resolves to JUCE's bundled frontend library.
    const auto path = url == "/" ? juce::String ("index.html")
                                 : url.fromFirstOccurrenceOf ("/", false, false);
    const auto fileName = path.fromLastOccurrenceOf ("/", false, false);

   #if defined (MICFX_UI_SOURCE_DIR)
    // Debug builds read the UI straight from the source tree: after editing ui/,
    // right-click the UI -> Reload. No rebuild (or new mic permission prompt) needed.
    const auto file = path == "juce/index.js" ? juce::File (MICFX_JUCE_JS_FILE)
                                              : juce::File (MICFX_UI_SOURCE_DIR).getChildFile (path);

    if (juce::MemoryBlock contents; file.existsAsFile() && file.loadFileAsData (contents))
    {
        std::vector<std::byte> bytes (contents.getSize());
        std::memcpy (bytes.data(), contents.getData(), contents.getSize());
        return juce::WebBrowserComponent::Resource { std::move (bytes), getMimeType (fileName) };
    }
   #endif

    for (int i = 0; i < WebUI::namedResourceListSize; ++i)
    {
        if (fileName != WebUI::originalFilenames[i])
            continue;

        int size = 0;
        const auto* data = WebUI::getNamedResource (WebUI::namedResourceList[i], size);

        std::vector<std::byte> bytes ((size_t) size);
        std::memcpy (bytes.data(), data, (size_t) size);

        return juce::WebBrowserComponent::Resource { std::move (bytes), getMimeType (fileName) };
    }

    return std::nullopt;
}
