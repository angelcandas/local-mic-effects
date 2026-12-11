#include <set>
#include "AudioImport.h"
#include "DawBridge.h"

#include "analysis/TakeComp.h"
#include "daw/BackingVocals.h"

#include "daw/Quantize.h"
#include "daw/VoiceAlign.h"
#include "daw/Hitpoints.h"
#include "daw/ClipTools.h"
#include "daw/Patterns.h"
#include "daw/Loops.h"
#include "daw/MidiFileIO.h"
#include "daw/MidiEffects.h"
#include "CaptureRing.h"
#include "instruments/InstrumentProcessor.h"
#include "instruments/Kit.h"
#include "instruments/Sampler.h"
#include "StarterContent.h"

#include "Presets.h"
#include "FactoryChains.h"
#include "analysis/VoiceFit.h"
#include "dsp/FxModules.h"

#include <map>
#include <optional>
#include <numeric>
#include <variant>


namespace
{
    namespace ids = daw::ids;

    constexpr double peakSeconds = 0.02;
    constexpr int autosaveSeconds = 60;
    constexpr double maxImportMinutes = 30.0; // as Multitrack (Live mode's backing tracks)

    juce::var object (std::initializer_list<std::pair<const char*, juce::var>> properties)
    {
        auto* result = new juce::DynamicObject();
        for (const auto& [name, value] : properties)
            result->setProperty (name, value);
        return juce::var (result);
    }

    juce::var error (const juce::String& message)
    {
        return object ({ { "ok", message.isEmpty() }, { "error", message } });
    }

    // A numeric property as a number, whether the tree holds it as one or as text (as
    // a tree read from XML does); 0 if it's missing.
    double number (const juce::ValueTree& tree, const juce::Identifier& name)
    {
        const auto& value = tree[name];
        return value.isString() ? value.toString().getDoubleValue() : (double) value;
    }

    float peakToDecibels (float gain)
    {
        return juce::Decibels::gainToDecibels (gain, -100.0f);
    }

    // args.name, or fallback when it's missing.
    template <typename T>
    T arg (const juce::var& args, const char* name, T fallback)
    {
        return args.hasProperty (name) ? (T) args[name] : fallback;
    }
}

namespace
{
    // An instrument plugin's own editor in a window of its own (or a generic one with its
    // parameters when it has none). Keeps the instrument alive while it's open.
    class InstrumentWindow final : public juce::DocumentWindow
    {
    public:
        InstrumentWindow (const juce::String& title, daw::InstrumentPtr instrumentToShow, std::function<void()> onClose)
            : DocumentWindow (title, juce::Colour (0xff1b1d27), DocumentWindow::closeButton | DocumentWindow::minimiseButton),
              instrument (std::move (instrumentToShow)),
              closed (std::move (onClose))
        {
            auto* editor = instrument->hasEditor() ? instrument->createEditorAndMakeActive() : nullptr;
            if (editor == nullptr)
                editor = new juce::GenericAudioProcessorEditor (*instrument);

            setUsingNativeTitleBar (true);
            setContentOwned (editor, true);
            setResizable (editor->isResizable(), false);
            centreWithSize (juce::jmax (200, getWidth()), juce::jmax (100, getHeight()));
            setVisible (true);
            toFront (true);
        }

        ~InstrumentWindow() override { clearContentComponent(); } // the editor goes before the instrument

        void closeButtonPressed() override
        {
            juce::MessageManager::callAsync ([callback = closed] { if (callback) callback(); });
        }

        const daw::InstrumentPtr instrument;

    private:
        std::function<void()> closed;
    };

    juce::String instrumentKind (const juce::String& format)
    {
        return format.toLowerCase().removeCharacters (" ");
    }
}

struct DawBridge::ExportJob
{
    std::atomic<double> progress { 0.0 };
    std::atomic<bool> cancel { false }, finished { false };
    daw::Exporter::Result result;
};

struct DawBridge::StemJob
{
    enum Phase { downloading, loading, splitting };
    std::atomic<int> phase { loading };
    std::atomic<double> progress { 0.0 };
    std::atomic<bool> cancel { false }, finished { false };
    juce::ValueTree clip; // a copy, taken when the split started
    int trackId = -1;
    stems::Result result;
    std::atomic<juce::int64> splitStartedMs { 0 }; // when separating began (after download and load)
    std::atomic<bool> gpu { false };               // separating on the GPU (Core ML), not the CPU
    juce::String note;                             // why the GPU wasn't used, when it was meant to be; set before finished
    bool autoMix = false; // started by Auto Mix, which listens once it's done
    stems::Quality quality = stems::Quality::fourStems;

    // Rebalance: re-mixes the clip's stems (separated first unless cached) into `mixed`.
    bool rebalance = false;
    std::vector<float> gains;  // dB per stem
    juce::File original, mixed;
    juce::String settings;     // JSON stored on the clip
    int clipId = -1;
    std::atomic<bool> mixing { false };
};

struct DawBridge::AutoMixJob
{
    std::atomic<double> progress { 0.0 };
    std::atomic<bool> cancel { false }, finished { false };
    juce::File reference;                     // set for a reference match
    analysis::SessionAnalyser::Result result; // the tracks, or (reference) the mix
    analysis::Profile referenceProfile;

    // Phase: a copy of the session's tracks and the roles known before listening, to
    // measure which ones recorded the same sound (when phase is on).
    juce::ValueTree session;
    std::map<int, analysis::Role> knownRoles;
    std::vector<analysis::TrackPairAlignment> alignments;

    // Listen and correct (check): the plan rendered on a copy, measured and corrected.
    bool check = false;
    analysis::MixCorrection correction;
};

struct DawBridge::MixCheckJob
{
    std::atomic<double> progress { 0.0 };
    std::atomic<bool> cancel { false }, finished { false };
    analysis::SessionAnalyser::Result tracks;
    analysis::Profile mix;
    bool cancelled = false;
};

struct DawBridge::TakeCompJob
{
    std::atomic<double> progress { 0.0 };
    std::atomic<bool> cancel { false }, finished { false };
    std::vector<juce::ValueTree> tracks; // copies, taken when it started
    std::vector<std::pair<int, analysis::CompPlan>> plans; // by track id
    int keyTonic = -1;
    bool keyMinor = false;
};

// One "toMidi" conversion. Times in `notes` are the analysed audio's own seconds, plus `origin`
// (where the analysed stretch starts in the file); finishToMidi moves them onto the timeline.
struct DawBridge::ToMidiJob
{
    std::atomic<bool> cancel { false }, finished { false };
    juce::String kind, error;
    int clipId = 0, trackId = 0, transpose = 0;
    double clipStart = 0.0, clipOffset = 0.0, clipLength = 0.0;
    double origin = 0.0;
    daw::warp::Map map;
    juce::String name;
    std::vector<analysis::tomidi::Note> notes;
};

struct DawBridge::SongMapJob
{
    std::atomic<double> progress { 0.0 };
    std::atomic<bool> cancel { false }, finished { false };
    analysis::structure::SongMap map;
    juce::String error;
    double offset = 0.0;
    int clip = -1;
};

// One "backingVocals" build. Chord times are the lead file's own seconds.
struct DawBridge::BackingJob
{
    std::atomic<bool> cancel { false }, finished { false };
    std::atomic<double> progress { 0.0 };
    int clipId = 0, trackId = 0;
    std::vector<analysis::harmony::Part> parts;
    analysis::harmony::Feel feel = analysis::harmony::Feel::tight;
    std::shared_ptr<const analysis::pitch::Track> track;
    std::vector<analysis::harmony::TimedChord> chords;
    analysis::KeyEstimate key; // of the other tracks, when they were listened to
    bool listened = false;     // the other tracks were listened to for chords
    bool separate = false;     // one audio track per voice, else one track with all of them
};

// The second half of a "backingVocals" build: the voices rendered to audio files.
struct DawBridge::BackingRender
{
    std::atomic<bool> cancel { false }, finished { false };
    std::atomic<double> progress { 0.0 };
    int trackId = 0;
    double clipStart = 0.0;
    bool separate = false;
    juce::String error;
    juce::Array<juce::File> files;       // one per voice, or one with them all
    juce::StringArray names;
    std::vector<float> volumes, pans;    // per file
    std::vector<juce::String> partNames; // per voice
    int chords = 0;
    bool listened = false;
    juce::String key;
};

struct DawBridge::KeyJob
{
    std::atomic<double> progress { 0.0 };
    std::atomic<bool> cancel { false }, finished { false };
    analysis::SessionAnalyser::Result result;
};

struct DawBridge::ChordsJob
{
    std::atomic<double> progress { 0.0 };
    std::atomic<bool> cancel { false }, finished { false };
    std::vector<std::pair<double, analysis::Chord>> chords; // seconds on the timeline
    juce::String error;
};

struct DawBridge::FitJob
{
    std::atomic<double> progress { 0.0 };
    std::atomic<bool> cancel { false }, finished { false };
    analysis::SessionAnalyser::Result result;
    int track = -1;
};

namespace
{
    const char* styleKey (analysis::MixStyle style)
    {
        switch (style)
        {
            case analysis::MixStyle::pop:      return "pop";
            case analysis::MixStyle::ballad:   return "ballad";
            case analysis::MixStyle::rock:     return "rock";
            case analysis::MixStyle::coaching: return "coaching";
            case analysis::MixStyle::hipHop:     return "hiphop";
            case analysis::MixStyle::rnb:        return "rnb";
            case analysis::MixStyle::acoustic:   return "acoustic";
            case analysis::MixStyle::electronic: return "electronic";
            case analysis::MixStyle::jazz:       return "jazz";
            case analysis::MixStyle::lofi:       return "lofi";
            case analysis::MixStyle::speech:     return "speech";
        }
        return "pop";
    }

    analysis::MixStyle styleFromKey (const juce::String& key)
    {
        for (auto style : analysis::allStyles)
            if (key == styleKey (style))
                return style;
        return analysis::MixStyle::pop;
    }

    constexpr const char* autoMixUndoName = "Auto Mix";
    constexpr const char* mixCheckUndoName = "Mix Check";

    // A track's volume ride for the page: [[seconds, dB], ...].
    juce::var describeRide (const juce::ValueTree& track)
    {
        juce::Array<juce::var> points;
        for (const auto& point : daw::Edit::getVolumeRide (track))
            points.add (juce::Array<juce::var> { point.time, point.db });
        return points;
    }

    // A clip's volume envelope for the page: [[seconds into the clip's audio, dB], ...].
    juce::var describeEnvelope (const juce::ValueTree& clip)
    {
        juce::Array<juce::var> points;
        for (const auto& point : daw::Edit::getClipEnvelope (clip))
            points.add (juce::Array<juce::var> { point.time, point.db });
        return points;
    }

    // The TRACK a clip is on (through a take lane), invalid for none.
    juce::ValueTree trackOf (const juce::ValueTree& clip)
    {
        for (auto tree = clip.getParent(); tree.isValid(); tree = tree.getParent())
            if (tree.hasType (daw::ids::TRACK))
                return tree;
        return {};
    }

    // A track's automation lanes for the page: [{ target, points: [[seconds, value]...] }]
    // (see Edit::setLane for the targets).
    juce::var describeLanes (const juce::ValueTree& track)
    {
        juce::Array<juce::var> lanes;
        for (const auto& target : daw::Edit::getLaneTargets (track))
        {
            juce::Array<juce::var> list;
            for (const auto& point : daw::Edit::getLane (track, target))
                list.add (juce::Array<juce::var> { point.time, (double) point.value });
            auto* lane = new juce::DynamicObject();
            lane->setProperty ("target", target);
            lane->setProperty ("points", list);
            lanes.add (juce::var (lane));
        }
        return lanes;
    }

    // The tempo map for the page: [[beat, bpm, ramp], ...], the first at beat 0.
    juce::var describeTempo (const daw::TempoMap& tempo)
    {
        juce::Array<juce::var> points;
        for (const auto& point : tempo.getPoints())
            points.add (juce::Array<juce::var> { point.beat, point.bpm, point.ramp });
        return points;
    }

    // A track's effect automation for the page: [{ insert, type, value, points: [[seconds, value]...] }].
    juce::var describeAutomation (const juce::ValueTree& track)
    {
        juce::Array<juce::var> lanes;
        for (const auto& insert : daw::Edit::getInserts (track))
            for (const auto& [valueId, points] : daw::Edit::getInsertAutomation (insert))
            {
                juce::Array<juce::var> list;
                for (const auto& point : points)
                    list.add (juce::Array<juce::var> { point.time, point.value });
                auto* lane = new juce::DynamicObject();
                lane->setProperty ("insert", (int) insert[ids::id]);
                lane->setProperty ("type", insert[ids::type].toString());
                lane->setProperty ("value", valueId);
                lane->setProperty ("base", insert.getProperty (juce::Identifier (valueId), 0.0f));
                lane->setProperty ("points", list);
                lanes.add (juce::var (lane));
            }
        return lanes;
    }

    // What an edit command is called in "Undo ..." (the page shows it on the Undo button).
    juce::String describeUndoStep (const juce::String& command, const juce::var& args)
    {
        if (command == "setTrack" || command == "setMaster")
        {
            static const std::pair<const char*, const char*> keys[] {
                { "volume", "Volume" }, { "pan", "Pan" }, { "mute", "Mute" }, { "solo", "Solo" }, { "arm", "Arm" },
                { "monitor", "Monitor" }, { "monitorMode", "Monitor" }, { "name", "Rename track" }, { "colour", "Track colour" }, { "input", "Track input" },
                { "inGain", "Input gain" }, { "outGain", "Output gain" }, { "transpose", "Track key" },
                { "clearRide", "Clear volume ride" }, { "clearAutomation", "Clear effect automation" },
                { "polarity", "Polarity" }, { "nudge", "Nudge track" } };
            for (const auto& [key, name] : keys)
                if (args.hasProperty (key))
                    return name;
            return command == "setMaster" ? "Master change" : "Track change";
        }

        static const std::map<juce::String, const char*> names {
            { "addTrack", "Add track" }, { "addMidiTrack", "Add MIDI track" }, { "removeTrack", "Delete track" },
            { "duplicateTrack", "Duplicate track" }, { "moveTrack", "Move track" }, { "linkTracks", "Link tracks" }, { "alignTrack", "Align" },
            { "unlinkTrack", "Unlink track" }, { "moveClip", "Move clip" }, { "trimStart", "Trim clip" }, { "trimEnd", "Trim clip" },
            { "clipFades", "Fade" }, { "clipGain", "Clip gain" }, { "clipEnvelope", "Clip envelope" }, { "split", "Split clip" }, { "removeClip", "Delete clip" },
            { "duplicate", "Duplicate clip" }, { "pasteClip", "Paste clip" }, { "setClip", "Clip change" },
            { "normaliseClip", "Normalise clip" }, { "stripSilence", "Strip silence" }, { "addMidiClip", "Add MIDI clip" },
            { "editNotes", "Edit notes" }, { "editControllers", "Edit controllers" }, { "addInsert", "Add effect" }, { "addPluginInsert", "Add plug-in" }, { "removeInsert", "Remove effect" },
            { "moveInsert", "Move effect" }, { "setInsert", "Effect change" }, { "insertFile", "Load effect file" }, { "pasteInserts", "Paste effects" },
            { "duplicateInsert", "Duplicate effect" }, { "copyInsert", "Copy effect" }, { "replaceInsert", "Replace effect" },
            { "renameInsert", "Rename effect" }, { "setInsertListenTo", "Sidechain" }, { "insertAB", "Effect A/B" }, { "loadChain", "Load chain" },
            { "groupInserts", "Group into a rack" }, { "ungroupInsert", "Ungroup rack" }, { "addRackChain", "Add chain" },
            { "removeRackChain", "Remove chain" }, { "renameRackChain", "Rename chain" }, { "setPluginPanel", "Plug-in knobs" },
            { "setMacro", "Macro" }, { "mapMacro", "Map to macro" }, { "unmapMacro", "Unmap from macro" }, { "nameMacro", "Name macro" },
            { "loadPreset", "Load preset" }, { "setSend", "Send level" }, { "setOutput", "Track output" },
            { "groupTracks", "Group tracks" }, { "ungroup", "Ungroup tracks" }, { "setGroup", "Move to group" },
            { "addReturn", "Add return" }, { "removeReturn", "Delete return" }, { "moveReturn", "Move return" },
            { "tempo", "Tempo" }, { "tempoMap", "Tempo change" }, { "beatsPerBar", "Time signature" }, { "loop", "Loop range" },
            { "addMarker", "Add marker" }, { "setMarker", "Marker change" }, { "removeMarker", "Delete marker" },
            { "defineTempo", "Tempo definition" }, { "tempoFromClip", "Project tempo from clip" }, { "stretchClip", "Stretch clip" },
            { "flattenClip", "Make warp permanent" }, { "quantize", "Quantize" }, { "alignVoice", "Align to lead" }, { "setHitpoints", "Hitpoints" }, { "hitpointAction", "Hitpoints" }, { "setWarp", "Warp" }, { "clearWarp", "Clear warp" }, { "detectTempo", "Detect tempo" },
            { "addInstrument", "Change instrument" }, { "addMidiFx", "Add MIDI effect" }, { "setMidiFx", "MIDI effect change" },
            { "removeMidiFx", "Remove MIDI effect" }, { "moveMidiFx", "Move MIDI effect" }, { "key", "Song key" }, { "chords", "Chord track" }, { "guide", "Practice guide" }, { "fitChain", "Fit to this track" }, { "songMap", "Song map" }, { "clearMuteSolo", "Clear mute and solo" },
            { "soloExclusive", "Solo" }, { "import", "Import" }, { "importFile", "Import" }, { "autoMix", "Auto Mix" }, { "mixCheck", "Mix Check" },
            { "addStarterPattern", "Add starter pattern" },
            { "addPattern", "New pattern" }, { "setPattern", "Pattern change" }, { "removePattern", "Delete pattern" },
            { "addSlotFromClip", "Clip to launcher" }, { "addMidiSlot", "New launcher clip" }, { "moveSlot", "Move launcher clip" },
            { "removeSlot", "Delete launcher clip" }, { "setSlot", "Launcher clip change" }, { "setScenes", "Scenes" },
            { "insertScene", "Insert scene" }, { "removeScene", "Delete scene" }, { "duplicateScene", "Duplicate scene" },
            { "setSceneName", "Rename scene" }, { "setLaunchQuantize", "Launch quantize" }, { "writeSlot", "Launcher clip to song" }, { "launchRecord", "Record performance" },
            { "setPart", "Pattern row" }, { "editPattern", "Edit pattern" }, { "setSteps", "Steps" },
            { "addPatternClip", "Place pattern" }, { "setPatternClip", "Pattern block change" },
            { "removePatternClip", "Delete pattern block" }, { "makePatternUnique", "Make pattern unique" },
            { "patternToClips", "Turn into MIDI clips" }, { "clipToPattern", "Make a pattern" },
            { "setPartMutes", "Mute rows" }, { "splitPattern", "Split by track" },
            { "addPatternClips", "Draw patterns" }, { "removePatternClips", "Erase pattern blocks" },
            { "splitPatternClip", "Cut pattern block" },
        };
        if (command == "mixVersion")
        {
            static const std::map<juce::String, const char*> actions {
                { "add", "New mix version" }, { "recall", "Switch mix version" }, { "compare", "Compare mix versions" },
                { "update", "Update mix version" }, { "rename", "Rename mix version" }, { "remove", "Delete mix version" } };
            const auto it = actions.find (args["action"].toString());
            return it != actions.end() ? it->second : "Mix version";
        }
        if (command == "section")
        {
            static const std::map<juce::String, const char*> actions {
                { "add", "Add section" }, { "range", "Resize section" }, { "kind", "Section kind" }, { "move", "Move section" },
                { "duplicate", "Duplicate section" }, { "delete", "Delete section" } };
            const auto it = actions.find (args["action"].toString());
            return it != actions.end() ? it->second : "Section";
        }
        if (command == "timeRange")
        {
            static const std::map<juce::String, const char*> actions {
                { "split", "Split at the range" }, { "delete", "Delete the range" }, { "duplicate", "Duplicate the range" },
                { "deleteTime", "Delete time" }, { "insertSilence", "Insert silence" } };
            const auto it = actions.find (args["action"].toString());
            return it != actions.end() ? it->second : "Range edit";
        }
        if (const auto it = names.find (command); it != names.end())
            return it->second;
        return command;
    }

    // A track's sends for the page: [{ target (return id), level (dB, -inf when off), pre }].
    juce::var describeSends (const juce::ValueTree& track)
    {
        juce::Array<juce::var> sends;
        for (const auto& send : track)
        {
            if (! send.hasType (daw::ids::SEND))
                continue;

            const auto level = (float) (double) send.getProperty (daw::ids::level, -100.0);
            sends.add (object ({ { "target", (int) send[daw::ids::target] },
                                 { "level", level >= daw::Edit::minSendDb ? (double) level : -100.0 },
                                 { "pre", (bool) send.getProperty (daw::ids::pre, false) } }));
        }
        return sends;
    }
}

//==============================================================================
DawBridge::DawBridge (PluginProcessor& p, juce::PropertiesFile& s, Emit e, std::function<juce::int64()> latency)
    : processor (p),
      edit (p.getDawEdit()),
      engine (p.getDawEngine()),
      project (p.getDawProject()),
      settings (s),
      emit (std::move (e)),
      roundTripLatency (std::move (latency))
{
    edit.getState().addListener (this);
    project.setAutosaveInterval (autosaveSeconds);

    // The action layer hears the events that finish its long actions (Auto Mix listening...).
    actions = std::make_unique<DawActions> (processor, *this);
    emit = [this, inner = std::move (emit)] (const juce::Identifier& event, const juce::var& payload)
    {
        actions->onEvent (event, payload);
        inner (event, payload);
    };
    if (isAvailable() && settings.getBoolValue ("dawMcpOn", false))
    {
        if (settings.getValue ("mcpToken").isEmpty())
            settings.setValue ("mcpToken", McpServer::makeToken());
        startMcpServer();
    }

    // The app starts in Live, with no DAW project open: the page shows the recent projects
    // (Live and DAW) to pick from. The Live sound is the one the app left off with, and
    // belongs to the Live project that was open.
    if (isAvailable())
        if (const juce::File last (settings.getValue ("liveProject")); last.existsAsFile())
            liveFile = last;

    engine.setMetronomeVolume ((float) settings.getDoubleValue ("dawClickVolume", 1.0));
    engine.setPunch (settings.getBoolValue ("dawPunch", false));
    engine.setPreRollBars (settings.getIntValue ("dawPreRoll", 1));
    engine.setClickOnlyRecording (settings.getBoolValue ("dawClickOnlyRecording", false));

    processor.getPluginHost().onScanFinished = [this]
    {
        auto& host = processor.getPluginHost();
        engine.retryMissingPlugins(); // an effect plugin that wasn't there may be now
        emit ("dawPlugins", object ({ { "scanning", false }, { "progress", 1.0 }, { "count", host.getInstruments().size() },
                                      { "failed", host.getFailedFiles().size() } }));
    };
}

DawBridge::~DawBridge()
{
    if (isAvailable())
        autosaveLive(); // quitting keeps the Live project
    *alive = false;
    mcpServer.reset(); // first: its connections may be waiting for the message thread
    McpServer::removeDiscoveryFile();
    edit.getState().removeListener (this);
    processor.getPluginHost().onScanFinished = nullptr;
    instrumentWindows.clear();
    pluginWindows.clear();
    touchWatches.clear();

    if (exportJob != nullptr)
        exportJob->cancel = true;
    if (bounceJob != nullptr)
        bounceJob->cancel = true;
    if (autoMixJob != nullptr)
        autoMixJob->cancel = true;
    if (mixCheckJob != nullptr)
        mixCheckJob->cancel = true;
    if (stemJob != nullptr)
        stemJob->cancel = true;
    if (keyJob != nullptr)
        keyJob->cancel = true;
    if (chordsJob != nullptr)
        chordsJob->cancel = true;
    if (fitJob != nullptr)
        fitJob->cancel = true;
    if (songMapJob != nullptr)
        songMapJob->cancel = true;
    if (toMidiJob != nullptr)
        toMidiJob->cancel = true;
    if (backingJob != nullptr)
        backingJob->cancel = true;
    if (backingRender != nullptr)
        backingRender->cancel = true;
    if (takeCompJob != nullptr)
        takeCompJob->cancel = true;
}

bool DawBridge::isAvailable()
{
    if (availableForTesting)
        return true;

   #if JucePlugin_Build_Standalone
    return juce::JUCEApplicationBase::isStandaloneApp();
   #else
    return false;
   #endif
}

void DawBridge::setMode (bool daw)
{
    if (daw && ! isAvailable())
        return;

    if (daw && edit.getTracks().isEmpty())
    {
        // A new session starts with one track, ready to sing on.
        auto track = edit.addTrack ("Vocal");
        track.setProperty (ids::arm, true, nullptr);
        track.setProperty (ids::monitor, true, nullptr);
        edit.getUndoManager().clearUndoHistory();
    }

    if (daw && ! processor.isDawMode())
        autosaveLive(); // leaving Live keeps its project as it is
    if (! daw && processor.isDawMode())
        closeDawProject(); // Live and DAW projects are separate: leaving the DAW closes its project

    if (! daw)
        engine.stop();

    processor.setDawMode (daw);
    settings.setValue ("dawMode", daw);
    sessionChanged = true;
}

void DawBridge::closeDawProject()
{
    engine.stop();
    project.close();
    daw::Edit fresh;
    edit.replaceState (fresh.getState());
    edit.getUndoManager().clearUndoHistory();
    peakCache.clear();
    settings.setValue ("dawProject", juce::String());
    sessionChanged = true;
}

//==============================================================================
// Live projects.
namespace
{
    constexpr const char* liveExtension = ".micfxlive";
    constexpr int maxRecentProjects = 12;
}

juce::String DawBridge::saveLiveProject (const juce::File& requested)
{
    const auto file = requested.hasFileExtension ("micfxlive") ? requested : requested.withFileExtension (liveExtension);
    juce::MemoryBlock state;
    processor.getStateInformation (state);

    if (! file.getParentDirectory().createDirectory())
        return "Couldn't make the folder for " + file.getFileName() + ".";

    juce::TemporaryFile temp (file);
    if (! temp.getFile().replaceWithData (state.getData(), state.getSize()) || ! temp.overwriteTargetFileWithTemporary())
        return "Couldn't write " + file.getFileName() + ".";

    liveFile = file;
    settings.setValue ("liveProject", file.getFullPathName());
    rememberRecent (file, true);
    sessionChanged = true;
    return {};
}

juce::var DawBridge::openLiveProject (const juce::File& file)
{
    juce::MemoryBlock state;
    if (! file.existsAsFile() || ! file.loadFileAsData (state)
        || juce::AudioProcessor::getXmlFromBinary (state.getData(), (int) state.getSize()) == nullptr)
        return error (file.getFileName() + " isn't a MicFX Live project.");

    if (processor.isDawMode())
        closeDawProject();
    else if (liveFile != file)
        autosaveLive();

    setMode (false);
    processor.setStateInformation (state.getData(), (int) state.getSize());
    liveFile = file;
    settings.setValue ("liveProject", file.getFullPathName());
    rememberRecent (file, true);
    sessionChanged = true;
    return error ({});
}

juce::var DawBridge::newLiveProject (const juce::File& requested)
{
    const auto file = requested.hasFileExtension ("micfxlive") ? requested : requested.withFileExtension (liveExtension);
    if (processor.isDawMode())
        closeDawProject();
    else
        autosaveLive();

    setMode (false);
    processor.setCurrentProgram (0); // a fresh Live sound: the first preset
    const auto result = saveLiveProject (file);
    return error (result);
}

// Every ~20 s, and when leaving Live or quitting: the Live project is kept as it is.
void DawBridge::autosaveLive()
{
    if (liveFile == juce::File() || processor.isDawMode())
        return;

    if (const auto result = saveLiveProject (liveFile); result.isNotEmpty())
        juce::Logger::writeToLog ("[MicFX] " + result);
}

void DawBridge::rememberRecent (const juce::File& file, bool isLive)
{
    const auto line = juce::String (isLive ? "live" : "daw") + "\t" + file.getFullPathName();
    auto recent = juce::StringArray::fromLines (settings.getValue ("recentProjects"));
    recent.removeEmptyStrings();
    recent.removeString (line);
    recent.insert (0, line);
    recent.removeRange (maxRecentProjects, recent.size());
    settings.setValue ("recentProjects", recent.joinIntoString ("\n"));
}

// The start screen: { recent: [{ type: "live" | "daw", name, path }], current: { type, name, path } }.
juce::var DawBridge::describeProjects() const
{
    auto recent = juce::StringArray::fromLines (settings.getValue ("recentProjects"));
    if (recent.isEmpty()) // from before Live projects: the DAW's list
        for (const auto& path : juce::StringArray::fromLines (settings.getValue ("dawRecentProjects")))
            recent.add ("daw\t" + path);

    juce::Array<juce::var> list;
    const auto currentPath = processor.isDawMode() ? project.getFolder().getFullPathName() : liveFile.getFullPathName();

    for (const auto& line : recent)
    {
        const auto isLive = line.upToFirstOccurrenceOf ("\t", false, false) == "live";
        const juce::File file (line.fromFirstOccurrenceOf ("\t", false, false));
        if (file == juce::File() || (isLive ? ! file.existsAsFile() : ! daw::Project::isProjectFolder (file)))
            continue;

        list.add (object ({ { "type", isLive ? "live" : "daw" }, { "name", file.getFileNameWithoutExtension() },
                            { "path", file.getFullPathName() }, { "current", file.getFullPathName() == currentPath },
                            { "modified", (double) file.getLastModificationTime().toMilliseconds() } }));
    }

    const auto isDaw = processor.isDawMode();
    return object ({ { "recent", list },
                     { "current", object ({ { "type", isDaw ? "daw" : "live" },
                                            { "name", isDaw ? (project.isOpen() ? project.getName() : juce::String ("Untitled"))
                                                            : (liveFile != juce::File() ? liveFile.getFileNameWithoutExtension() : juce::String ("Untitled")) },
                                            { "path", currentPath },
                                            { "open", isDaw ? project.isOpen() : liveFile != juce::File() } }) } });
}

void DawBridge::rememberProject()
{
    settings.setValue ("dawProject", project.isOpen() ? project.getFolder().getFullPathName() : juce::String());

    if (! project.isOpen())
        return;

    // Most recent first, at most 8.
    auto recent = juce::StringArray::fromLines (settings.getValue ("dawRecentProjects"));
    recent.removeString (project.getFolder().getFullPathName());
    recent.insert (0, project.getFolder().getFullPathName());
    recent.removeEmptyStrings();
    recent.removeRange (8, recent.size());
    settings.setValue ("dawRecentProjects", recent.joinIntoString ("\n"));
    rememberRecent (project.getFolder(), false);
}

juce::var DawBridge::describeRecentProjects() const
{
    juce::Array<juce::var> list;
    for (const auto& path : juce::StringArray::fromLines (settings.getValue ("dawRecentProjects")))
        if (const juce::File folder (path); path.isNotEmpty() && daw::Project::isProjectFolder (folder))
            list.add (object ({ { "name", folder.getFileNameWithoutExtension() }, { "path", path } }));
    return list;
}

// The templates the New menu offers: the built-in ones and your own.
juce::var DawBridge::describeTemplates() const
{
    juce::Array<juce::var> builtIn, mine;
    for (const auto& t : daw::templates::getBuiltIn())
        builtIn.add (object ({ { "source", "builtin:" + juce::String (t.key) }, { "name", t.name }, { "description", t.description } }));
    for (const auto& t : daw::templates::listUser())
        mine.add (object ({ { "source", "user:" + t.name }, { "name", t.name } }));
    return object ({ { "ok", true }, { "error", juce::String() }, { "builtIn", builtIn }, { "mine", mine } });
}

// Puts a built-in template into the (empty) session: tracks with their vocal chains and
// instruments, sends to the reverb, tempo, loop, click.
void DawBridge::applyBuiltInTemplate (const daw::templates::Template& t)
{
    auto& host = processor.getPluginHost();
    const auto& presets = getPresets();
    const auto returns = edit.getReturns();

    edit.setTempo (t.tempo);
    edit.setBeatsPerBar (t.beatsPerBar);

    for (const auto& spec : t.tracks)
    {
        const juce::String instrument (spec.instrument);
        juce::ValueTree track;

        if (instrument.isNotEmpty())
            track = edit.addMidiTrack (spec.name, host.findInstrument (instrument).value_or (daw::instruments::getDefault()));
        else
            track = edit.addTrack (spec.name);

        const auto id = (int) track[ids::id];
        if (juce::String (spec.colour).isNotEmpty())
            edit.getTrack (id).setProperty (ids::colour, juce::String (spec.colour), nullptr);

        for (size_t p = 0; p < presets.size(); ++p)
            if (juce::String (spec.chain).isNotEmpty() && juce::String (presets[p].name) == spec.chain)
            {
                loadPresetInto (id, (int) p);
                break;
            }

        if (spec.reverbSendDb > daw::Edit::minSendDb && ! returns.isEmpty())
            edit.setSend (id, (int) returns.getFirst()[ids::id], spec.reverbSendDb);

        if (spec.arm)
        {
            edit.setTrackArm (id, true);
            edit.setTrackMonitor (id, true);
        }
    }

    if (t.loopBars > 0)
        edit.setLoop (true, 0.0, t.loopBars * t.beatsPerBar * 60.0 / t.tempo);

    engine.setMetronome (t.metronome);
    engine.setCountInBars (t.countInBars);
    edit.getUndoManager().clearUndoHistory();
}

juce::File DawBridge::getRecordingFolder() const
{
    return project.isOpen() ? project.getAudioFolder() : Recorder::getDefaultFolder();
}

//==============================================================================
// A channel's 8 macros: [{ name, value, maps: [{ insert, param, min, max }] }].
juce::var DawBridge::describeMacros (const juce::ValueTree& channel) const
{
    juce::Array<juce::var> list;
    const auto macros = daw::Edit::getMacros (channel);
    for (int index = 0; index < daw::Edit::numMacros; ++index)
    {
        const auto macro = macros.isValid() ? macros.getChildWithProperty (ids::index, index) : juce::ValueTree();
        juce::Array<juce::var> maps;
        for (const auto& map : macro)
            maps.add (object ({ { "insert", (int) map[ids::insert] }, { "param", map[ids::param].toString() },
                                { "min", (double) map[ids::min] }, { "max", (double) map[ids::max] } }));
        list.add (object ({ { "name", macro[ids::name].toString() }, { "value", macro.isValid() ? (double) macro[ids::value] : 0.0 }, { "maps", maps } }));
    }
    return list;
}

// Listens to one running plug-in: the parameter last moved in its own window (a plug-in
// tells its host about the changes its window makes; the values the host sets aren't).
struct DawBridge::TouchWatch final : private juce::AudioProcessorListener
{
    explicit TouchWatch (daw::InstrumentPtr p) : plugin (std::move (p)) { plugin->addListener (this); }
    ~TouchWatch() override { plugin->removeListener (this); }

    daw::InstrumentPtr plugin;
    std::atomic<int> touched { -1 }; // any thread
    int reported = -1;
    std::map<int, float> moved;      // panel values seen away from what was handed over, once

private:
    void audioProcessorParameterChanged (juce::AudioProcessor*, int index, float) override { touched.store (index); }
    void audioProcessorParameterChangeGestureBegin (juce::AudioProcessor*, int index) override { touched.store (index); }
    void audioProcessorChanged (juce::AudioProcessor*, const ChangeDetails&) override {}
};

juce::var DawBridge::describeInserts (const juce::ValueTree& owner) const
{
    juce::Array<juce::var> list;

    for (const auto& insert : daw::Edit::getInserts (owner))
    {
        const auto isPlugin = daw::Edit::isPluginInsert (insert);
        auto* values = new juce::DynamicObject();
        for (int i = 0; i < insert.getNumProperties(); ++i)
            if (const auto name = insert.getPropertyName (i); name != ids::id && name != ids::type && name != ids::file
                && name != ids::label && name != ids::ab && name != ids::abOther && name != ids::listenTo
                && (! isPlugin || (name.toString().startsWith ("plugin") && name != ids::plugin)
                    || (name.toString().startsWith ("p") && name.toString().substring (1).containsOnly ("0123456789"))))
                values->setProperty (name, number (insert, name));

        // Its own name ("" for the effect's), which value set plays ("a"/"b"; "" while it
        // has no second set; plug-ins have none) and the delay it adds right now.
        const auto latency = engine.getInsertLatencySamples ((int) insert[ids::id]);
        auto entry = object ({ { "id", (int) insert[ids::id] }, { "type", insert[ids::type].toString() }, { "values", juce::var (values) },
                               { "name", daw::Edit::getInsertName (insert) },
                               { "ab", daw::Edit::hasAB (insert) ? juce::String (daw::Edit::isShowingB (insert) ? "b" : "a") : juce::String() },
                               { "latencyMs", std::round (latency * 1000.0 / juce::jmax (1.0, engine.getSampleRate()) * 100.0) / 100.0 } });

        // Sidechain: the track its detector hears (0: itself, or a track that's gone).
        if (daw::Edit::canListen (insert))
        {
            const auto source = daw::Edit::getInsertListenTo (insert);
            entry.getDynamicObject()->setProperty ("listenTo", source != 0 && edit.getTrack (source).isValid() ? source : 0);
        }

        // An effect plugin: which one, whether it's running (or why not), and its window.
        if (isPlugin)
        {
            const auto insertId = (int) insert[ids::id];
            const auto running = engine.getInsertPlugin (insertId) != nullptr;
            auto error = engine.getInsertPluginError (insertId);
            entry.getDynamicObject()->setProperty ("plugin", object ({
                { "id", insert[ids::plugin].toString() }, { "name", insert[ids::name].toString() },
                { "vendor", insert[ids::vendor].toString() }, { "format", insert[ids::format].toString() },
                { "loaded", running }, { "error", error },
                { "windowOpen", pluginWindows.count (insertId) > 0 } }));

            // Its panel (the parameters shown as knobs on its card) and the parameter last
            // moved in its window.
            const auto plugin = engine.getInsertPlugin (insertId);
            const auto parameterOf = [&] (int index) -> juce::AudioProcessorParameter*
            {
                if (plugin == nullptr || ! juce::isPositiveAndBelow (index, plugin->getParameters().size()))
                    return nullptr;
                return plugin->getParameters()[index];
            };
            juce::Array<juce::var> panel;
            for (const auto index : daw::PluginInsert::getPanel (insert))
            {
                const auto valueId = daw::PluginInsert::panelValueId (index);
                if (! insert.hasProperty (juce::Identifier (valueId)))
                    continue;
                auto* parameter = parameterOf (index);
                panel.add (object ({ { "index", index }, { "param", valueId },
                                     { "name", parameter != nullptr ? parameter->getName (40) : "Parameter " + juce::String (index + 1) },
                                     { "text", parameter != nullptr ? parameter->getText ((float) insert[juce::Identifier (valueId)], 24) : juce::String() } }));
            }
            auto* plug = entry["plugin"].getDynamicObject();
            plug->setProperty ("panel", panel);
            if (const auto it = touchWatches.find (insertId); it != touchWatches.end() && it->second->reported >= 0)
                if (auto* parameter = parameterOf (it->second->reported))
                    plug->setProperty ("lastTouched", object ({ { "index", it->second->reported }, { "name", parameter->getName (40) } }));
        }
        if (insert.hasProperty (ids::file))
            entry.getDynamicObject()->setProperty ("file", insert[ids::file].toString());
        // A rack: its chains, each with its name and effects.
        if (daw::Edit::isRackInsert (insert))
        {
            juce::Array<juce::var> chains;
            for (const auto& chain : insert)
                if (chain.hasType (ids::CHAIN))
                    chains.add (object ({ { "name", chain[ids::name].toString() }, { "inserts", describeInserts (chain) } }));
            entry.getDynamicObject()->setProperty ("chains", chains);
        }
        list.add (entry);
    }

    return list;
}

juce::var DawBridge::describeControllers (const juce::ValueTree& clip) const
{
    juce::Array<juce::var> points;

    for (const auto& point : clip)
        if (point.hasType (ids::CTRL))
            points.add (object ({ { "id", (int) point[ids::id] }, { "kind", point[ids::kind].toString() }, { "number", (int) number (point, ids::number) },
                                  { "time", number (point, ids::time) }, { "value", (int) number (point, ids::value) } }));

    return points;
}

juce::var DawBridge::describeNotes (const juce::ValueTree& clip) const
{
    juce::Array<juce::var> notes;

    for (const auto& note : clip)
        if (note.hasType (ids::NOTE))
            notes.add (object ({ { "id", (int) note[ids::id] }, { "pitch", (int) number (note, ids::pitch) },
                                 { "time", number (note, ids::time) }, { "length", number (note, ids::length) },
                                 { "velocity", (int) number (note, ids::velocity) } }));

    return notes;
}

// A MIDI track's MIDI effects (MIDIFX), in order, every value typed.
static juce::var describeMidiFx (const juce::ValueTree& track)
{
    juce::Array<juce::var> list;
    if (! daw::Edit::isMidiTrack (track))
        return list;

    for (const auto& fx : daw::Edit::getMidiFxOf (track))
    {
        const auto get = [&] (const char* name, const juce::var& fallback) { return fx.getProperty (name, fallback); };
        list.add (object ({ { "id", (int) fx[ids::id] }, { "type", fx[ids::type].toString() }, { "on", (bool) get ("on", true) },
                            { "rate", (double) get ("rate", 0.25) }, { "pattern", get ("pattern", "up").toString() },
                            { "octaves", (int) get ("octaves", 1) }, { "gate", (double) get ("gate", 0.8) },
                            { "latch", (bool) get ("latch", false) },
                            { "shape", get ("shape", "key").toString() }, { "level", (double) get ("level", 0.85) },
                            { "scale", get ("scale", "song").toString() }, { "root", (int) get ("root", 0) },
                            { "snap", get ("snap", "nearest").toString() } }));
    }
    return list;
}

juce::var DawBridge::describeInstrument (const juce::ValueTree& track) const
{
    if (! daw::Edit::isMidiTrack (track))
        return {};

    const auto instrument = track.getChildWithName (ids::INSTRUMENT);
    const auto trackId = (int) track[ids::id];
    const auto format = instrument[ids::format].toString();

    return object ({ { "id", instrument[ids::plugin].toString() }, { "name", instrument[ids::name].toString() },
                     { "kind", instrumentKind (format) }, { "vendor", instrument[ids::vendor].toString() },
                     { "loaded", engine.getInstrument (trackId) != nullptr }, { "error", engine.getInstrumentError (trackId) },
                     { "hasWindow", daw::instruments::hasWindow (instrument[ids::plugin].toString()) },
                     { "windowOpen", instrumentWindows.count (trackId) > 0 } });
}

// A warp map's markers as [[source, target], ...], only those near a clip's window (from
// offset to offset + length, rendered time) plus one either side, so the page interpolates
// it exactly there (a musical map runs from -1e5 to 1e5 s).
static juce::var describeMarkers (const daw::warp::Map& map, double offset, double length)
{
    const auto& markers = map.getMarkers();
    juce::Array<juce::var> list;
    for (size_t i = 0; i < markers.size(); ++i)
    {
        const auto before = i + 1 < markers.size() && markers[i + 1].target < offset - 1.0;
        const auto after = i > 0 && markers[i - 1].target > offset + length + 1.0;
        if (! before && ! after)
            list.add (juce::Array<juce::var> { markers[i].source, markers[i].target });
    }
    return list;
}

// A tempo definition as the page sends it: [[seconds, beat], ...] (anything else: none).
static daw::Edit::BeatMap parseBeatMapArg (const juce::var& list)
{
    daw::Edit::BeatMap map;
    if (const auto* points = list.getArray())
        for (const auto& p : *points)
            if (p.isArray() && p.size() >= 2)
                map.push_back ({ (double) p[0], (double) p[1] });
    return map;
}

// 32-bit float, so a flattened clip plays exactly what it played. Returns an error, empty on success.
static juce::String writeFloatWav (const juce::File& file, const juce::AudioBuffer<float>& audio, double sampleRate)
{
    file.deleteFile();
    std::unique_ptr<juce::OutputStream> stream = std::make_unique<juce::FileOutputStream> (file);
    if (! static_cast<juce::FileOutputStream&> (*stream).openedOk())
        return "Couldn't write " + file.getFullPathName() + ".";
    auto writer = juce::WavAudioFormat().createWriterFor (stream, juce::AudioFormatWriterOptions{}
                                                                      .withSampleRate (sampleRate)
                                                                      .withNumChannels (audio.getNumChannels())
                                                                      .withBitsPerSample (32));
    if (writer == nullptr || ! writer->writeFromAudioSampleBuffer (audio, 0, audio.getNumSamples()))
        return "Couldn't write " + file.getFullPathName() + ".";
    return {};
}

static juce::var describeBeatMap (const daw::Edit::BeatMap& map)
{
    if (map.empty())
        return {};
    juce::Array<juce::var> list;
    for (const auto& p : map)
        list.add (juce::Array<juce::var> { p.seconds, p.beat });
    return list;
}

juce::var DawBridge::describeRanges (const std::vector<std::pair<double, double>>& ranges)
{
    juce::Array<juce::var> list;
    for (const auto& [from, to] : ranges)
        list.add (juce::Array<juce::var> { from, to });
    return list;
}

// Warp markers as the page sends them: { markers } for clip `id`, or { clips: [{ id, markers }] }.
static std::vector<std::pair<int, std::vector<daw::warp::Marker>>> parseWarpList (const juce::var& args, int id)
{
    const auto parse = [] (const juce::var& list)
    {
        std::vector<daw::warp::Marker> markers;
        if (const auto* pairs = list.getArray())
            for (const auto& pair : *pairs)
                if (pair.isArray() && pair.size() == 2)
                    markers.push_back ({ (double) pair[0], (double) pair[1] });
        return markers;
    };
    std::vector<std::pair<int, std::vector<daw::warp::Marker>>> result;
    if (const auto* clips = args["clips"].getArray(); clips != nullptr && args["clips"].size() > 0 && clips->getFirst().isObject())
    {
        for (const auto& entry : *clips)
            result.emplace_back ((int) entry.getProperty ("id", -1), parse (entry["markers"]));
    }
    else
        result.emplace_back (id, parse (args["markers"]));
    return result;
}

// The note edits a page sends ({ start, end, pitch, shift, ... } each), in range.
static std::vector<analysis::pitch::Note> parsePitchNotes (const juce::var& list)
{
    std::vector<analysis::pitch::Note> notes;
    if (const auto* array = list.getArray())
        for (const auto& n : *array)
        {
            analysis::pitch::Note note;
            note.start = arg (n, "start", 0.0);
            note.end = arg (n, "end", 0.0);
            note.pitch = arg (n, "pitch", 0.0f);
            note.shift = arg (n, "shift", 0.0f);
            note.straighten = arg (n, "straighten", 0.0f);
            note.vibrato = arg (n, "vibrato", 1.0f);
            note.formant = arg (n, "formant", 0.0f);
            note.gain = arg (n, "gain", 0.0f);
            note.transition = arg (n, "transition", analysis::pitch::Note::defaultTransition);
            notes.push_back (note);
        }
    return notes;
}

juce::var DawBridge::describeSession()
{
    const auto& state = edit.getState();
    juce::Array<juce::var> tracks;

    // An audio clip as the page draws it (in a track's comp or in a take lane).
    const auto describeAudioClip = [this] (const juce::ValueTree& clip)
    {
            const juce::File file (clip[ids::file].toString());
            const auto warpSettings = daw::Edit::getWarpSettings (clip);
            const auto audio = engine.getAudioPool().get (file, warpSettings);

            juce::Array<juce::var> markers;
            for (const auto& m : daw::Edit::getShownWarp (clip))
                markers.add (juce::Array<juce::var> { m.source, m.target });

            // Typed explicitly: the page does arithmetic on these, and text ("0.0") breaks it.
            return object ({ { "id", (int) clip[ids::id] }, { "name", clip[ids::name].toString() }, { "file", file.getFullPathName() },
                           { "start", number (clip, ids::start) }, { "offset", number (clip, ids::offset) },
                           { "length", number (clip, ids::length) }, { "gain", number (clip, ids::gain) },
                           { "fadeIn", number (clip, ids::fadeIn) }, { "fadeOut", number (clip, ids::fadeOut) },
                           { "envelope", describeEnvelope (clip) },
                           { "mute", (bool) clip.getProperty (ids::mute, false) },
                           { "transpose", number (clip, ids::transpose) }, { "warp", markers }, { "warpBypass", (bool) clip.getProperty (ids::warpBypass, false) },
                           { "timeBypass", (bool) clip.getProperty (ids::timeBypass, false) },
                           { "hitsEdited", daw::hitpoints::hasStored (clip) },
                           // Changes whenever its stored hitpoints do (the editor asks for them again).
                           { "hitsKey", juce::String::toHexString ((clip[ids::hitFilter].toString() + "/" + clip[ids::hitpoints].toString()).hashCode64()) },
                           // Musical clips: the whole map (file -> rendered time, with the bend) and the free warp
                           // alone (file -> straight time), for the editor's tabs and stretch factors.
                           { "timeMap", daw::Edit::isMusical (clip) ? describeMarkers (daw::Edit::getEffectiveWarp (clip), number (clip, ids::offset), number (clip, ids::length)) : juce::var() },
                           { "freeWarp", daw::Edit::isMusical (clip) ? describeMarkers (daw::Edit::getClipWarp (clip), number (clip, ids::offset), number (clip, ids::length)) : juce::var() },
                           { "stretch", daw::warp::getAlgorithmKey (warpSettings.algorithm) }, { "formant", warpSettings.formant },
                           { "musical", daw::Edit::isMusical (clip) }, { "clipTempo", daw::Edit::getClipTempo (clip) },
                           // Its tempo definition, [[seconds, beat], ...] in the file's own time (none: steady at clipTempo from 0).
                           { "beatMap", describeBeatMap (daw::Edit::getBeatMap (clip)) },
                           { "pitchEdited", ! warpSettings.notes.empty() || ((bool) clip.getProperty (ids::warpBypass, false) && ! daw::Edit::getClipNotes (clip).empty()) },
                           // The audio the clip plays (its file, or a rendered copy): the page keys waveforms on it.
                           { "audioKey", warpSettings.isNeutral() ? file.getFullPathName() : daw::AudioPool::getWarpKey (file, warpSettings) },
                           { "fileLength", audio != nullptr ? (double) audio->getNumSamples() / engine.getSampleRate() : -1.0 },
                           // While its copy renders: the stretches of it ([from, to] seconds into the copy) still to come.
                           { "renderingRanges", describeRanges (engine.getAudioPool().getRenderingRanges (file, warpSettings)) },
                           { "missing", ! file.existsAsFile() },
                           { "rebalanced", clip.hasProperty (ids::rebalanceFrom) },
                           { "take", (int) clip.getProperty (ids::take, -1) } });
    };

    const auto describeClip = [&] (const juce::ValueTree& clip)
    {
        if (daw::Edit::isMidiClip (clip))
            return object ({ { "id", (int) clip[ids::id] }, { "name", clip[ids::name].toString() }, { "midi", true },
                             { "start", number (clip, ids::start) }, { "offset", number (clip, ids::offset) },
                             { "length", number (clip, ids::length) }, { "gain", 0.0 }, { "fadeIn", 0.0 }, { "fadeOut", 0.0 },
                             { "mute", (bool) clip.getProperty (ids::mute, false) }, { "file", juce::String() },
                             { "fileLength", -1.0 }, { "missing", false }, { "notes", describeNotes (clip) }, { "controllers", describeControllers (clip) } });
        return describeAudioClip (clip);
    };

    for (const auto& track : edit.getTracks())
    {
        juce::Array<juce::var> clips;

        for (const auto& clip : track)
        {
            if (! clip.hasType (ids::CLIP))
                continue;

            clips.add (describeClip (clip));
        }

        // The clip launcher's slots: { id, row, beats, loop, clip } (the clip as above).
        juce::Array<juce::var> slots;
        for (const auto& slot : edit.getSlots ((int) track[ids::id]))
            if (const auto clip = daw::Edit::getSlotClip (slot); clip.isValid())
                slots.add (object ({ { "id", (int) slot[ids::id] }, { "row", (int) number (slot, ids::row) },
                                     { "beats", daw::Edit::getSlotBeats (slot) }, { "loop", daw::Edit::getSlotLoop (slot) },
                                     { "clip", describeClip (clip) } }));

        tracks.add (object ({ { "id", (int) track[ids::id] }, { "name", track[ids::name].toString() }, { "colour", track[ids::colour].toString() },
                              { "volume", number (track, ids::volume) }, { "pan", number (track, ids::pan) },
                              { "inGain", number (track, ids::inGain) }, { "outGain", number (track, ids::outGain) },
                              { "mute", (bool) track[ids::mute] }, { "solo", (bool) track[ids::solo] },
                              { "arm", (bool) track[ids::arm] }, { "monitor", (bool) track[ids::monitor] },
                              { "monitorMode", daw::Edit::getTrackMonitorMode (track) },
                              { "transpose", number (track, ids::transpose) }, { "ride", describeRide (track) }, { "automation", describeAutomation (track) },
                              { "lanes", describeLanes (track) },
                              { "link", daw::Edit::getLink (track) },
                              { "frozen", daw::Edit::isFrozen (track) },
                              { "polarity", daw::Edit::getPolarity (track) }, { "nudge", daw::Edit::getNudge (track) },
                              { "inserts", describeInserts (track) }, { "macros", describeMacros (track) }, { "clips", clips }, { "slots", slots },
                              { "output", daw::Edit::getTrackOutput (track) }, { "sends", describeSends (track) },
                              { "group", daw::Edit::getTrackGroup (track) },
                              { "input", [&track]
                                {
                                    const auto input = daw::Edit::getTrackInput (track);
                                    juce::Array<juce::var> list;
                                    if (input.left != daw::Edit::noInput) list.add (input.left);
                                    if (input.right != daw::Edit::noInput) list.add (input.right);
                                    return list;
                                }() },
                              { "kind", daw::Edit::isMidiTrack (track) ? "midi" : "audio" },
                              { "takes", [&]
                                {
                                    juce::Array<juce::var> takes;
                                    for (const auto& take : track)
                                    {
                                        if (! take.hasType (ids::TAKE))
                                            continue;
                                        juce::Array<juce::var> takeClips;
                                        for (const auto& clip : take)
                                            if (clip.hasType (ids::CLIP) && ! daw::Edit::isMidiClip (clip))
                                                takeClips.add (describeAudioClip (clip));
                                        takes.add (object ({ { "id", (int) take[ids::id] }, { "name", take[ids::name].toString() }, { "clips", takeClips } }));
                                    }
                                    return takes;
                                }() },
                              { "takesShown", (bool) track.getProperty (ids::takesShown, false) },
                              { "listenTake", daw::Edit::getListenTake (track) },
                              { "instrument", describeInstrument (track) },
                              { "midiFx", describeMidiFx (track) },
                              { "keyNames", describeKeyNames ((int) track[ids::id]) },
                              { "kitPans", describeKitPans ((int) track[ids::id]) } }));
    }

    const auto master = edit.getMaster();
    auto& undo = edit.getUndoManager();

    juce::Array<juce::var> returns;
    for (const auto& bus : edit.getReturns())
        returns.add (object ({ { "id", (int) bus[ids::id] }, { "name", bus[ids::name].toString() }, { "colour", bus[ids::colour].toString() },
                               { "volume", number (bus, ids::volume) }, { "pan", number (bus, ids::pan) },
                               { "inGain", number (bus, ids::inGain) }, { "outGain", number (bus, ids::outGain) },
                               { "mute", (bool) bus[ids::mute] }, { "solo", (bool) bus[ids::solo] },
                               { "group", daw::Edit::isGroup (bus) }, { "folded", (bool) bus.getProperty (ids::folded, false) },
                               { "sends", describeSends (bus) },
                               { "inserts", describeInserts (bus) }, { "macros", describeMacros (bus) },
                               { "lanes", describeLanes (bus) } }));

    if (lastInputNames.isEmpty())
        lastInputNames = getInputNames();

    juce::Array<juce::var> inputs;
    for (const auto& name : lastInputNames)
        inputs.add (name);

    return object ({
        { "available", isAvailable() },
        { "inputs", inputs },
        { "mode", processor.isDawMode() ? "daw" : "live" },
        { "project", object ({ { "open", project.isOpen() }, { "name", project.isOpen() ? project.getName() : juce::String ("Untitled") },
                               { "path", project.getFolder().getFullPathName() }, { "dirty", project.hasUnsavedChanges() },
                               { "recoverable", project.getRecoverableBackup().getFileName() },
                               { "missing", project.getMissingFiles().size() } }) },
        { "liveProject", object ({ { "open", liveFile != juce::File() }, { "path", liveFile.getFullPathName() },
                                   { "name", liveFile != juce::File() ? liveFile.getFileNameWithoutExtension() : juce::String ("Untitled") } }) },
        { "tempo", edit.getTempo() },
        { "tempoMap", describeTempo (edit.getTempoMap()) },
        { "beatsPerBar", edit.getBeatsPerBar() },
        { "key", object ({ { "key", edit.getKey() }, { "minor", edit.isKeyMinor() },
                           { "name", analysis::KeyEstimate::getName (edit.getKey(), edit.isKeyMinor()) } }) },
        { "chords", describeChords() },
        { "guide", describeGuide() },
        // Mix versions (Edit::addMixVersion): { current, previous (ids, -1: none), versions: [{ id, name }] }.
        { "mixes", [this]
          {
              juce::Array<juce::var> versions;
              for (const auto& mix : edit.getMixVersions())
                  versions.add (object ({ { "id", (int) mix[ids::id] }, { "name", mix[ids::name].toString() } }));
              return object ({ { "current", edit.getCurrentMixVersion() }, { "previous", edit.getPreviousMixVersion() }, { "versions", versions } });
          }() },
        { "markers", [this]
          {
              juce::Array<juce::var> markers;
              for (const auto& m : edit.getMarkers())
              {
                  auto marker = object ({ { "id", (int) m[ids::id] }, { "name", m[ids::name].toString() }, { "time", number (m, ids::time) } });
                  if (daw::Edit::isSection (m))
                      for (const auto& [key, value] : std::initializer_list<std::pair<const char*, juce::var>> {
                               { "length", number (m, ids::length) }, { "section", m[ids::section].toString() },
                               { "letter", (int) m[ids::letter] }, { "colour", m[ids::colour].toString() } })
                          marker.getDynamicObject()->setProperty (key, value);
                  markers.add (marker);
              }
              return juce::var (markers);
          }() },
        // Grooves saved from clips' hitpoints, for quantize: [{ name, bars, count }].
        { "grooves", [this]
          {
              juce::Array<juce::var> grooves;
              for (const auto& g : daw::hitpoints::parseGrooves (edit.getState()[ids::grooves].toString()))
                  grooves.add (object ({ { "name", g.name }, { "bars", g.bars }, { "count", (int) g.offsets.size() } }));
              return juce::var (grooves);
          }() },
        { "metronomeVolume", engine.getMetronomeVolume() },
        { "recent", describeRecentProjects() },
        { "loop", object ({ { "on", (bool) state.getProperty (ids::loopOn, false) }, { "start", number (state, ids::loopStart) },
                            { "end", number (state, ids::loopEnd) } }) },
        { "metronome", engine.getMetronome() },
        { "countIn", engine.getCountInBars() },
        { "punch", engine.getPunch() },
        { "automationMode", daw::AutomationRecorder::modeKey (automationRecorder.getMode()) },
        { "lanesFollowClips", lanesFollowClips },
        { "preRoll", engine.getPreRollBars() },
        { "clickOnlyRecording", engine.getClickOnlyRecording() },
        { "canUndo", undo.canUndo() },
        { "canRedo", undo.canRedo() },
        { "undoName", undo.getUndoDescription() },
        { "redoName", undo.getRedoDescription() },
        { "undoList", [&undo]
          {
              juce::Array<juce::var> names;
              for (const auto& name : undo.getUndoDescriptions())
                  if (names.size() < 30)
                      names.add (name);
              return juce::var (names);
          }() },
        { "view", state[ids::viewState].toString() },
        { "returns", returns },
        { "master", object ({ { "volume", number (master, ids::volume) }, { "pan", number (master, ids::pan) }, { "inGain", number (master, ids::inGain) },
                              { "outGain", number (master, ids::outGain) }, { "inserts", describeInserts (master) }, { "macros", describeMacros (master) },
                              { "lanes", describeLanes (master) } }) },
        { "cue", [&]
          {
              const auto cue = edit.getCue();
              return object ({ { "id", daw::Edit::cueId }, { "on", daw::Edit::isCueOn (cue) }, { "voice", number (cue, ids::voice) },
                               { "music", number (cue, ids::music) }, { "volume", number (cue, ids::volume) },
                               { "inGain", number (cue, ids::inGain) }, { "outGain", number (cue, ids::outGain) },
                               { "inserts", describeInserts (cue) }, { "macros", describeMacros (cue) } });
          }() },
        { "tracks", tracks },
        { "patterns", describePatterns() },
        { "patternClips", describePatternClips() },
        { "patternMode", engine.getPatternMode() },
        { "patternRecording", engine.isPatternRecording() },
        { "patternRecording", engine.isPatternRecording() },
        { "patternSnap", engine.getPatternSnap() },
        { "sceneCount", edit.getSceneCount() },
        { "scenes", [this]
          {
              juce::Array<juce::var> names;
              for (int row = 0; row < edit.getSceneCount(); ++row)
                  names.add (edit.getSceneName (row));
              return names;
          }() },
        { "launchQuantize", edit.getLaunchQuantize() },
    });
}

int DawBridge::finishPerformance()
{
    // One undo step for the whole performance.
    edit.getUndoManager().beginNewTransaction ("Record performance");
    const auto made = engine.finishPerformance();
    edit.getUndoManager().beginNewTransaction();
    sessionChanged = true;
    return made;
}

juce::var DawBridge::describeKitPans (int trackId) const
{
    // A Kit's pad pans by note ("36": -0.2), for the rack's pan knobs; void for other instruments.
    auto* instrument = dynamic_cast<micfx::inst::InstrumentProcessor*> (engine.getInstrument (trackId).get());
    if (instrument == nullptr || micfx::inst::asKit (instrument->getEngine()) == nullptr)
        return {};

    auto* pans = new juce::DynamicObject();
    for (int pad = 0; pad < micfx::inst::KitSampler::numPads; ++pad)
        if (auto* value = instrument->getState().getRawParameterValue ("p" + juce::String (pad) + "Pan"))
            pans->setProperty (juce::String (micfx::inst::KitSampler::noteForPad (pad)), (double) value->load());
    return juce::var (pans);
}

juce::var DawBridge::describeKeyNames (int trackId) const
{
    // The names on an instrument's keys (a drum kit's sounds), from the running instrument
    // itself (so a kit with its own samples can name them). Empty for plugins and synths.
    auto* names = new juce::DynamicObject();
    if (auto* instrument = dynamic_cast<micfx::inst::InstrumentProcessor*> (engine.getInstrument (trackId).get()))
        if (instrument->getSpec().keyName)
            for (int note = 0; note < 128; ++note)
                if (const auto name = instrument->getKeyName (note); name.isNotEmpty()) // a Kit names its keys per instance
                    names->setProperty (juce::String (note), name);
    return juce::var (names);
}

juce::var DawBridge::describePatterns() const
{
    // Typed explicitly, as the rest of the session (a loaded project's values are text).
    juce::Array<juce::var> patterns;
    for (const auto& pattern : edit.getPatterns())
    {
        juce::Array<juce::var> parts;
        for (const auto& part : pattern)
        {
            if (! part.hasType (ids::PART))
                continue;

            juce::Array<juce::var> rows, muted;
            for (auto note : daw::Edit::getPartRows (part))
                rows.add (note);
            for (auto note : daw::Edit::getPartMuted (part))
                muted.add (note);
            auto* levels = new juce::DynamicObject();
            for (const auto& [note, level] : daw::Edit::getPartLevels (part))
                levels->setProperty (juce::String (note), (double) level);

            parts.add (object ({ { "track", (int) number (part, ids::track) }, { "drum", (bool) part.getProperty (ids::drum, false) },
                                 { "rows", rows }, { "stepNote", (int) part.getProperty (ids::stepNote, daw::Edit::defaultStepNote) },
                                 { "mute", (bool) part.getProperty (ids::mute, false) }, { "muted", muted }, { "levels", juce::var (levels) },
                                 { "notes", describeNotes (part) } }));
        }

        patterns.add (object ({ { "id", (int) pattern[ids::id] }, { "name", pattern[ids::name].toString() },
                                { "colour", pattern[ids::colour].toString() }, { "length", daw::Edit::getPatternLength (pattern) },
                                { "step", daw::Edit::getPatternStep (pattern) },
                                { "swing", juce::jlimit (0.0, 1.0, number (pattern, ids::swing)) }, { "parts", parts } }));
    }
    return patterns;
}

juce::var DawBridge::describePatternClips() const
{
    const auto tempo = edit.getTempoMap();
    juce::Array<juce::var> clips;
    for (const auto& clip : edit.getPatternClips())
    {
        const auto start = number (clip, ids::start), length = number (clip, ids::length);
        clips.add (object ({ { "id", (int) clip[ids::id] }, { "pattern", (int) number (clip, ids::pattern) },
                             { "start", start }, { "length", length },
                             { "startSeconds", tempo.toSeconds (start) }, { "endSeconds", tempo.toSeconds (start + length) },
                             { "row", (int) number (clip, ids::row) }, { "mute", (bool) clip.getProperty (ids::mute, false) },
                             { "offset", (double) number (clip, ids::offset) } }));
    }
    return clips;
}

juce::var DawBridge::describeStatus()
{
    const auto rate = engine.getSampleRate();
    auto* peaks = new juce::DynamicObject();

    auto* chains = new juce::DynamicObject();

    const auto addChain = [&] (int id)
    {
        const auto [in, out] = engine.takeChainPeaks (id);
        chains->setProperty (juce::String (id), object ({ { "in", fx::peakToDecibels (in) }, { "out", fx::peakToDecibels (out) } }));
    };

    // Each strip's level: the louder side, and left and right for the mixer's stereo meters.
    auto* stereo = new juce::DynamicObject();
    const auto addPeaks = [&] (int id)
    {
        const auto [left, right] = engine.takePeaks (id);
        stereo->setProperty (juce::String (id), juce::Array<juce::var> { peakToDecibels (left), peakToDecibels (right) });
        return peakToDecibels (juce::jmax (left, right));
    };

    for (const auto& track : edit.getTracks())
    {
        peaks->setProperty (juce::String ((int) track[ids::id]), addPeaks ((int) track[ids::id]));
        addChain ((int) track[ids::id]);
    }

    for (const auto& bus : edit.getReturns())
    {
        peaks->setProperty (juce::String ((int) bus[ids::id]), addPeaks ((int) bus[ids::id]));
        addChain ((int) bus[ids::id]);
    }

    const auto masterPeak = addPeaks (daw::Edit::masterId);
    addPeaks (daw::Edit::cueId); // what goes to the headphones while the cue mix is on
    addChain (daw::Edit::cueId);

    addChain (daw::Edit::masterId);

    // The live readings of the inserts on screen (one track's, or the master's).
    auto* inserts = new juce::DynamicObject();
    if (watchedTrack >= 0 || watchedTrack == daw::Edit::cueId)
        engine.forEachInsert (watchedTrack, [&] (int insertId, fx::Module& module)
        {
            inserts->setProperty (juce::String (insertId), fx::describeMeter (module, spectrumAnalyser));
        });

    return object ({
        { "position", (double) engine.getPosition() / rate },
        { "length", (double) engine.getLength() / rate },
        { "playing", engine.isPlaying() },
        { "recording", engine.isRecording() },
        { "capture", engine.getCaptureAvailable() },
        { "recordStart", (double) engine.getRecordStart() / rate },
        { "input", peakToDecibels (processor.inputPeak.exchange (0.0f)) },
        { "master", masterPeak },
        { "tracks", juce::var (peaks) },
        { "stereo", juce::var (stereo) },
        { "chains", juce::var (chains) },
        { "inserts", juce::var (inserts) },
        { "loading", engine.getAudioPool().isLoading() },
        { "patternMode", engine.getPatternMode() },
        // The clip launcher, per track id: { playing (slot id or -1), queued (slot id, -2 stop,
        // -3 back to song, -1 none), on (plays the launcher, not its timeline), progress 0..1 }.
        { "launch", [this]
          {
              auto* launch = new juce::DynamicObject();
              for (const auto& track : edit.getTracks())
              {
                  const auto state = engine.getLaunchState ((int) track[ids::id]);
                  launch->setProperty (juce::String ((int) track[ids::id]),
                                       object ({ { "playing", state.playing }, { "queued", state.queued },
                                                 { "on", state.onLauncher }, { "progress", (double) state.progress } }));
              }
              return juce::var (launch);
          }() },
        { "onLauncher", engine.isAnyOnLauncher() },
        { "launchRecording", engine.isRecordingPerformance() },
        { "midiNotes", [this]
          {
              juce::Array<juce::var> held;
              const auto notes = engine.getHeldNotes();
              for (int n = 0; n < 128; ++n)
                  if (notes[(size_t) n])
                      held.add (n);
              return juce::var (held);
          }() },
    });
}

juce::var DawBridge::getPeaks (const juce::File& file, const daw::warp::Settings& settings)
{
    // A warped or transposed clip shows its rendered copy.
    const auto key = settings.isNeutral() ? file.getFullPathName() : daw::AudioPool::getWarpKey (file, settings);

    if (const auto it = peakCache.find (key); it != peakCache.end())
        return it->second;

    const auto audio = engine.getAudioPool().get (file, settings);
    if (audio == nullptr)
        return {}; // still decoding: the UI asks again

    const auto step = juce::jmax (1, (int) (peakSeconds * engine.getSampleRate()));
    juce::Array<juce::var> peaks;
    peaks.ensureStorageAllocated (audio->getNumSamples() / step + 1);

    for (int i = 0; i < audio->getNumSamples(); i += step)
        peaks.add (std::round (audio->getMagnitude (i, juce::jmin (step, audio->getNumSamples() - i)) * 1000.0f) / 1000.0f);

    auto result = object ({ { "seconds", peakSeconds }, { "peaks", peaks } });
    peakCache[key] = result;
    return result;
}

// Finer peaks for one stretch of a file, for drawing it zoomed in: the signed lowest
// and highest sample (over all channels) of each bin of about `seconds`. Not cached:
// the UI asks only for what is on screen.
juce::var DawBridge::getDetailPeaks (const juce::File& file, double start, double end, double seconds, const daw::warp::Settings& settings)
{
    const auto audio = engine.getAudioPool().get (file, settings);
    if (audio == nullptr || ! (end > start) || ! (seconds > 0.0))
        return {};

    constexpr int maxBins = 60000;
    const auto rate = engine.getSampleRate();
    const auto total = audio->getNumSamples();
    const auto first = juce::jlimit (0, total, (int) std::floor (start * rate));
    const auto last = juce::jlimit (first, total, (int) std::ceil (end * rate));
    const auto step = juce::jmax (1, (int) std::round (seconds * rate), (last - first) / maxBins + 1);

    juce::Array<juce::var> lows, highs;
    lows.ensureStorageAllocated ((last - first) / step + 1);
    highs.ensureStorageAllocated ((last - first) / step + 1);

    for (int i = first; i < last; i += step)
    {
        const auto count = juce::jmin (step, last - i);
        auto range = juce::Range<float>::emptyRange (0.0f);
        for (int channel = 0; channel < audio->getNumChannels(); ++channel)
        {
            const auto r = audio->findMinMax (channel, i, count);
            range = channel == 0 ? r : range.getUnionWith (r);
        }
        lows.add (std::round (range.getStart() * 10000.0f) / 10000.0f);
        highs.add (std::round (range.getEnd() * 10000.0f) / 10000.0f);
    }

    return object ({ { "start", first / rate }, { "end", last / rate }, { "seconds", step / rate },
                     { "min", lows }, { "max", highs } });
}

//==============================================================================
void DawBridge::updateInstrumentWindows()
{
    // What each MIDI track's instrument is now (a rebuild loads them after the edit).
    juce::String seen;
    for (const auto& track : edit.getTracks())
        if (daw::Edit::isMidiTrack (track))
        {
            const auto id = (int) track[ids::id];
            seen << id << ":" << juce::String::toHexString ((juce::pointer_sized_int) engine.getInstrument (id).get())
                 << ":" << engine.getInstrumentError (id) << ";";
        }

    // And each effect plugin insert's.
    for (const auto& [insertId, tree] : getPluginInserts())
        seen << "fx" << insertId << ":" << juce::String::toHexString ((juce::pointer_sized_int) engine.getInsertPlugin (insertId).get())
             << ":" << engine.getInsertPluginError (insertId) << ";";

    // A plugin whose delay changed (a look-ahead switched on in its window): the latency
    // compensation follows.
    engine.checkPluginLatency();

    if (seen == instrumentsSeen)
        return;

    instrumentsSeen = seen;
    sessionChanged = true;

    // Windows of instruments that were replaced or removed close.
    for (auto it = instrumentWindows.begin(); it != instrumentWindows.end();)
    {
        const auto* window = static_cast<InstrumentWindow*> (it->second.get());
        if (window->instrument != engine.getInstrument (it->first))
            it = instrumentWindows.erase (it);
        else
            ++it;
    }

    for (auto it = pluginWindows.begin(); it != pluginWindows.end();)
    {
        const auto* window = static_cast<InstrumentWindow*> (it->second.get());
        if (window->instrument != engine.getInsertPlugin (it->first))
            it = pluginWindows.erase (it);
        else
            ++it;
    }
}

void DawBridge::watchPluginParameters()
{
    std::set<int> running;
    for (const auto& [insertId, tree] : getPluginInserts())
    {
        auto* module = engine.getPluginInsert (insertId);
        const auto plugin = module != nullptr ? module->getPlugin() : nullptr;
        if (plugin == nullptr)
            continue;
        running.insert (insertId);

        auto& watch = touchWatches[insertId];
        if (watch == nullptr || watch->plugin != plugin)
            watch = std::make_unique<TouchWatch> (plugin);
        if (const auto touched = watch->touched.load(); touched != watch->reported)
        {
            watch->reported = touched;
            sessionChanged = true;
        }

        // A panel parameter the plug-in has somewhere else than it was handed (moved in its
        // window, a preset of its own): the insert takes it, as it does the plug-in's
        // settings (not an undo step).
        const auto& parameters = plugin->getParameters();
        for (const auto index : module->getPanel())
        {
            if (! juce::isPositiveAndBelow (index, parameters.size()))
                continue;
            const auto pushed = module->getPushed (index);
            const auto value = parameters[index]->getValue();
            if (std::isnan (pushed) || std::abs (value - pushed) <= 1.0e-4f)
            {
                watch->moved.erase (index);
                continue;
            }
            // Twice in a row at the same value (so not a value the audio thread is handing
            // over right now).
            if (const auto seen = watch->moved.find (index); seen == watch->moved.end() || std::abs (seen->second - value) > 1.0e-6f)
            {
                watch->moved[index] = value;
                continue;
            }
            watch->moved.erase (index);
            module->setPushed (index, value);
            auto insert = edit.getInsert (insertId);
            insert.setProperty (juce::Identifier (daw::PluginInsert::panelValueId (index)), value, nullptr);
        }
    }

    for (auto it = touchWatches.begin(); it != touchWatches.end();)
        it = running.count (it->first) > 0 ? std::next (it) : touchWatches.erase (it);
}

juce::var DawBridge::describePluginParameters (int insertId) const
{
    juce::Array<juce::var> list;
    if (const auto plugin = engine.getInsertPlugin (insertId))
    {
        const auto& parameters = plugin->getParameters();
        for (int i = 0; i < juce::jmin (parameters.size(), 4096); ++i)
        {
            auto* parameter = parameters[i];
            const auto name = parameter->getName (60).trim();
            if (name.isEmpty() || ! parameter->isAutomatable())
                continue;
            list.add (object ({ { "index", i }, { "name", name }, { "text", parameter->getCurrentValueAsText() },
                                { "value", (double) parameter->getValue() } }));
        }
    }
    return list;
}

std::vector<std::pair<int, juce::ValueTree>> DawBridge::getPluginInserts() const
{
    std::vector<std::pair<int, juce::ValueTree>> found;
    std::function<void (const juce::ValueTree&)> collect = [&] (const juce::ValueTree& owner)
    {
        for (const auto& insert : daw::Edit::getInserts (owner))
        {
            if (daw::Edit::isPluginInsert (insert))
                found.emplace_back ((int) insert[ids::id], insert);
            for (const auto& chain : insert) // inside racks too
                if (chain.hasType (ids::CHAIN))
                    collect (chain);
        }
    };

    collect (edit.getMaster());
    for (const auto& track : edit.getTracks())
        collect (track);
    for (const auto& bus : edit.getReturns())
        collect (bus);
    return found;
}

juce::StringArray DawBridge::getInputNames() const
{
    if (inputNames != nullptr)
        if (auto names = inputNames(); ! names.isEmpty())
            return names;

    // Without the app's device: the processor's input channels.
    juce::StringArray names;
    for (int i = 0; i < juce::jmax (1, processor.getTotalNumInputChannels()); ++i)
        names.add ("Input " + juce::String (i + 1));
    return names;
}

// A pasted clip brings the automation that was under it when copied ({ fromTrack, fromStart }).
void DawBridge::pasteLanesWith (const juce::var& args, const juce::ValueTree& clip)
{
    if (! lanesFollowClips || ! args.hasProperty ("fromTrack") || ! clip.isValid())
        return;
    const auto from = (double) args["fromStart"];
    edit.copyLaneRange (args["fromTrack"], from, from + (double) clip[ids::length], trackOf (clip)[ids::id], clip[ids::start], false);
}

void DawBridge::recordMove (int trackId, const juce::String& target, float knob)
{
    if (engine.isPlaying() && edit.getChannel (trackId).isValid())
        automationRecorder.moved (trackId, target, knob, (double) engine.getPosition() / juce::jmax (1.0, engine.getSampleRate()));
}

void DawBridge::tick()
{
    updateInstrumentWindows();
    watchPluginParameters();

    if (liveFile != juce::File() && ! processor.isDawMode() && ++liveAutosaveTicks % 600 == 0) // every 20 s
        autosaveLive();
    automationRecorder.update ((double) engine.getPosition() / juce::jmax (1.0, engine.getSampleRate()), engine.isPlaying());

    if (auto& host = processor.getPluginHost(); host.isScanning() && ++scanTicks % 10 == 0)
        emit ("dawPlugins", object ({ { "scanning", true }, { "progress", host.getScanProgress() },
                                      { "name", juce::File (host.getScanningName()).getFileNameWithoutExtension() } }));

    // The interface's inputs (tracks pick from them): the session again when they change.
    if (++inputTicks % 10 == 1)
    {
        auto names = getInputNames();
        if (names != lastInputNames)
        {
            lastInputNames = std::move (names);
            sessionChanged = true;
        }
    }

    auto& undo = edit.getUndoManager();
    const auto dirty = project.hasUnsavedChanges();

    if (sessionChanged || dirty != lastDirty || undo.canUndo() != lastCanUndo || undo.canRedo() != lastCanRedo)
    {
        sessionChanged = false;
        lastDirty = dirty;
        lastCanUndo = undo.canUndo();
        lastCanRedo = undo.canRedo();
        emit ("dawSession", describeSession());
    }

    if (processor.isDawMode())
    {
        // Punch out: past the end of the punch range, stop and keep the take.
        if (engine.isPunchedOut())
        {
            engine.stopRecording();
            sessionChanged = true;
        }

        // A performance being recorded is written when the transport stops.
        if (engine.isRecordingPerformance() && ! engine.isPlaying())
            finishPerformance();

        // Stop at the end of the song, unless recording or looping (pattern mode always loops)
        // or the clip launcher plays.
        if (engine.isPlaying() && ! engine.isRecording() && engine.getPatternMode() < 0 && engine.getLength() > 0 && engine.getPosition() >= engine.getLength()
            && ! (bool) edit.getState().getProperty (ids::loopOn, false) && ! engine.isAnyOnLauncher())
            engine.stop();

        emit ("dawStatus", describeStatus());
    }

    if (autoMixJob != nullptr)
    {
        if (autoMixJob->finished)
        {
            auto job = std::move (autoMixJob);

            if (job->check)
            {
                // Cancelled: the plan stays as it was planned.
                if (! job->correction.cancelled)
                {
                    autoMixCorrection = std::move (job->correction);
                    replanAutoMix();
                }
                emit ("dawAutoMix", describeAutoMix());
            }
            else if (job->result.cancelled)
            {
                emit ("dawAutoMix", object ({ { "state", "cancelled" } }));
            }
            else if (job->reference != juce::File())
            {
                if (! job->result.mix.has_value() || job->referenceProfile.getNumFrames() == 0)
                {
                    emit ("dawAutoMix", object ({ { "state", "error" }, { "error", "Couldn't read " + job->reference.getFileName() + "." } }));
                }
                else
                {
                    autoMixReference = true;
                    autoMixReferenceName = job->reference.getFileNameWithoutExtension();
                    autoMixTicks.clear();
                    autoMixApplied = false;
                    autoMixPlan = analysis::planReferenceMatch (*job->result.mix, job->referenceProfile,
                                                                (float) edit.getMaster().getProperty (ids::volume, 0.0f));
                    analysis::labelMoves (autoMixPlan, {});
                    autoMixDirty = true;
                    saveAutoMixState();
                    emit ("dawAutoMix", describeAutoMix());
                }
            }
            else
            {
                // New analysis: the tracks' tags, and a guess from the sound for the rest.
                autoMixAnalysis = std::move (job->result);
                autoMixAlignments = std::move (job->alignments);
                std::map<int, analysis::Role> roles;
                const auto songSeconds = autoMixAnalysis->tracks.empty() ? 0.0
                                       : autoMixAnalysis->tracks.front().second.getNumFrames() * analysis::Profile::hopSeconds;

                for (const auto& [id, profile] : autoMixAnalysis->tracks)
                {
                    const auto track = edit.getTrack (id);
                    const auto byInstrument = guessRoleFromTrack (track);
                    roles[id] = track.hasProperty (ids::mixRole) ? analysis::getRoleFromKey (track[ids::mixRole].toString())
                              : byInstrument.has_value() ? *byInstrument
                                                         : analysis::guessRole (track[ids::name].toString(), profile, songSeconds);
                }

                autoMixRoles = roles;
                autoMixReference = false;
                autoMixTicks.clear(); // a new listen: its own list, every move at its default
                autoMixApplied = false;
                autoMixCorrection.reset();
                replanAutoMix();
                emit ("dawAutoMix", describeAutoMix());
                startAutoMixCheck();
            }
        }
        else
        {
            emit ("dawAutoMix", object ({ { "state", "analysing" }, { "progress", autoMixJob->progress.load() } }));
        }
    }

    if (mixCheckJob != nullptr)
    {
        if (mixCheckJob->finished)
        {
            auto job = std::move (mixCheckJob);
            if (job->cancelled)
            {
                emit ("dawMixCheck", object ({ { "state", "cancelled" } }));
            }
            else
            {
                mixCheckTracks = std::move (job->tracks);
                mixCheckMix = std::move (job->mix);
                mixCheckFixed.clear();
                mixCheckRoles.clear();
                const auto songSeconds = mixCheckMix.getNumFrames() * analysis::Profile::hopSeconds;
                for (const auto& [id, profile] : mixCheckTracks->tracks)
                {
                    const auto track = edit.getTrack (id);
                    const auto byInstrument = guessRoleFromTrack (track);
                    mixCheckRoles[id] = track.hasProperty (ids::mixRole) ? analysis::getRoleFromKey (track[ids::mixRole].toString())
                                      : byInstrument.has_value() ? *byInstrument
                                                                 : analysis::guessRole (track[ids::name].toString(), profile, songSeconds);
                }
                mixCheckReport = analysis::checkMix (*mixCheckTracks, mixCheckMix, buildMixCheckContext());
                emit ("dawMixCheck", describeMixCheck());
            }
        }
        else
        {
            emit ("dawMixCheck", object ({ { "state", "analysing" }, { "progress", mixCheckJob->progress.load() } }));
        }
    }

    if (stemJob != nullptr)
    {
        if (stemJob->finished)
        {
            auto job = std::move (stemJob);

            if (job->rebalance)
                finishRebalance (*job);
            else if (job->autoMix)
                finishAutoMixSplit (*job);
            else if (job->result.cancelled)
                emit ("dawStems", object ({ { "state", "cancelled" } }));
            else if (job->result.error.isNotEmpty())
                emit ("dawStems", object ({ { "state", "error" }, { "error", job->result.error } }));
            else
            {
                const auto added = addStemTracks (job->clip, job->trackId, job->result.files);
                const auto seconds = (juce::Time::getMillisecondCounter() - job->splitStartedMs.load()) / 1000.0;
                emit ("dawStems", (bool) added["ok"] ? object ({ { "state", "done" }, { "tracks", added["tracks"] }, { "seconds", seconds },
                                                                                                    { "gpu", job->gpu.load() }, { "note", job->note } })
                                                     : object ({ { "state", "error" }, { "error", added["error"] } }));
            }
        }
        else if (stemJob->autoMix)
        {
            // Auto Mix splitting a song first: its own panel shows the progress.
            emit ("dawAutoMix", object ({ { "state", "splitting" }, { "phase", stemJob->phase.load() },
                                          { "progress", stemJob->progress.load() } }));
        }
        else if (stemJob->rebalance)
        {
            static constexpr const char* phases[] { "downloading", "loading", "splitting" };
            emit ("dawRebalance", object ({ { "state", stemJob->mixing ? "mixing" : phases[juce::jlimit (0, 2, stemJob->phase.load())] },
                                            { "progress", stemJob->progress.load() }, { "gpu", stemJob->gpu.load() },
                                            { "clip", stemJob->clipId } }));
        }
        else
        {
            static constexpr const char* phases[] { "downloading", "loading", "splitting" };
            emit ("dawStems", object ({ { "state", phases[juce::jlimit (0, 2, stemJob->phase.load())] },
                                        { "progress", stemJob->progress.load() }, { "gpu", stemJob->gpu.load() } }));
        }
    }

    if (takeCompJob != nullptr)
    {
        if (takeCompJob->finished)
            finishTakeComp();
        else
            emit ("dawTakeComp", object ({ { "state", "analysing" }, { "progress", takeCompJob->progress.load() } }));
    }

    if (keyJob != nullptr)
    {
        if (keyJob->finished)
            finishKeyDetection();
        else
            emit ("dawKey", object ({ { "state", "analysing" }, { "progress", keyJob->progress.load() } }));
    }

    if (chordsJob != nullptr)
    {
        if (chordsJob->finished)
            finishChords();
        else
            emit ("dawChords", object ({ { "state", "analysing" }, { "progress", chordsJob->progress.load() } }));
    }

    if (fitJob != nullptr)
    {
        if (fitJob->finished)
            finishFit();
        else
            emit ("dawFit", object ({ { "state", "analysing" }, { "track", fitJob->track }, { "progress", fitJob->progress.load() } }));
    }

    if (songMapJob != nullptr)
    {
        if (songMapJob->finished)
            finishSongMap();
        else
            emit ("dawSongMap", object ({ { "state", "analysing" }, { "progress", songMapJob->progress.load() } }));
    }

    if (toMidiJob != nullptr)
    {
        if (toMidiJob->finished)
            finishToMidi();
        else
            emit ("dawToMidi", object ({ { "state", "analysing" }, { "clip", toMidiJob->clipId } }));
    }

    if (backingJob != nullptr)
    {
        if (backingJob->finished)
            finishBackingVocals();
        else
            emit ("dawBackingVocals", object ({ { "state", "analysing" }, { "clip", backingJob->clipId }, { "progress", backingJob->progress.load() } }));
    }

    if (backingRender != nullptr)
    {
        if (backingRender->finished)
            finishBackingRender();
        else
            emit ("dawBackingVocals", object ({ { "state", "analysing" }, { "stage", "rendering" }, { "progress", backingRender->progress.load() } }));
    }

    if (bounceJob != nullptr)
    {
        if (bounceJob->finished)
        {
            const auto job = std::move (bounceJob);
            auto answer = job->result.error.isNotEmpty() || job->result.cancelled || job->result.files.isEmpty()
                            ? object ({ { "ok", false }, { "error", job->result.cancelled ? juce::String() : job->result.error } })
                            : bounceIsFreeze ? applyFreeze (bounceTrack, job->result.files.getFirst(), bounceStart)
                                              : addBouncedTrack (bounceTrack, job->result.files.getFirst(), bounceStart);
            answer.getDynamicObject()->setProperty ("done", true);
            answer.getDynamicObject()->setProperty ("freeze", bounceIsFreeze);
            answer.getDynamicObject()->setProperty ("cancelled", job->result.cancelled);
            emit ("dawBounce", answer);
        }
        else
        {
            emit ("dawBounce", object ({ { "progress", bounceJob->progress.load() }, { "freeze", bounceIsFreeze } }));
        }
    }

    if (exportJob != nullptr)
    {
        if (exportJob->finished)
        {
            const auto& result = exportJob->result;
            juce::Array<juce::var> files;
            for (const auto& file : result.files)
                files.add (file.getFullPathName());

            emit ("dawExport", object ({ { "done", true }, { "cancelled", result.cancelled }, { "error", result.error },
                                         { "files", files }, { "peak", result.peakDecibels } }));
            exportJob.reset();
        }
        else
        {
            emit ("dawExport", object ({ { "progress", exportJob->progress.load() } }));
        }
    }
}

//==============================================================================
void DawBridge::withChooser (const juce::String& title, const juce::File& start, const juce::String& patterns, int flags,
                             std::function<juce::var (const juce::File&)> action, Complete complete)
{
    chooser = std::make_unique<juce::FileChooser> (title, start, patterns);
    chooser->launchAsync (flags, [action = std::move (action), complete = std::move (complete)] (const juce::FileChooser& fc)
    {
        const auto file = fc.getResult();

        if (file == juce::File())
            complete (object ({ { "ok", false }, { "cancelled", true } }));
        else
            complete (action (file));
    });
}

//==============================================================================
juce::var DawBridge::relinkMissing (const juce::File& picked, const juce::String& path)
{
    std::vector<juce::ValueTree> clips;
    std::function<void (juce::ValueTree)> collect = [&] (juce::ValueTree tree)
    {
        for (auto child : tree)
        {
            if (child.hasType (daw::ids::CLIP) && ! daw::Edit::isMidiClip (child))
                clips.push_back (child);
            else
                collect (child);
        }
    };
    collect (edit.getState());

    juce::StringArray missing;
    for (const auto& clip : clips)
        if (const juce::File file (clip[daw::ids::file].toString()); ! file.existsAsFile())
            missing.addIfNotAlreadyThere (file.getFullPathName());

    if (missing.isEmpty())
        return object ({ { "ok", true }, { "error", juce::String() }, { "relinked", 0 }, { "missing", 0 } });

    // Where each missing file is now.
    std::map<juce::String, juce::File> found;
    if (picked.existsAsFile() && path.isNotEmpty() && missing.contains (path))
        found[path] = picked;

    const auto folder = picked.isDirectory() ? picked : picked.getParentDirectory();
    for (const auto& lost : missing)
    {
        if (found.count (lost) != 0)
            continue;
        const auto name = juce::File (lost).getFileName();
        if (const auto direct = folder.getChildFile (name); direct.existsAsFile())
            found[lost] = direct;
        else if (picked.isDirectory())
            if (const auto matches = folder.findChildFiles (juce::File::findFiles, true, name); ! matches.isEmpty())
                found[lost] = matches.getFirst();
    }

    if (found.empty())
        return object ({ { "ok", false }, { "error", "None of the missing files are in " + folder.getFileName() + "." },
                         { "relinked", 0 }, { "missing", missing.size() } });

    auto& undo = edit.getUndoManager();
    undo.beginNewTransaction ("Locate missing files");
    for (auto& clip : clips)
        if (const auto it = found.find (juce::File (clip[daw::ids::file].toString()).getFullPathName()); it != found.end())
            clip.setProperty (daw::ids::file, it->second.getFullPathName(), &undo);
    undo.beginNewTransaction();

    engine.rebuildNow();
    sessionChanged = true;
    return object ({ { "ok", true }, { "error", juce::String() }, { "relinked", (int) found.size() },
                     { "missing", missing.size() - (int) found.size() } });
}

//==============================================================================
juce::var DawBridge::openProject (const juce::File& picked)
{
    const auto folder = daw::Project::findProjectFolder (picked);
    if (folder == juce::File())
        return error (picked.getFileName() + " isn't a MicFX project. Pick a .micfx folder, or the project.xml inside it.");

    engine.stop();
    if (! processor.isDawMode())
        autosaveLive();
    const auto result = project.open (folder);
    peakCache.clear();
    if (result.isEmpty())
        setMode (true);
    rememberProject();
    sessionChanged = true;
    return error (result);
}

juce::var DawBridge::newProject (const juce::File& folder)
{
    engine.stop();
    auto result = project.createNew (folder);

    if (result.isEmpty())
    {
        setMode (true); // adds the first track
        result = project.save();
    }

    peakCache.clear();
    rememberProject();
    sessionChanged = true;
    return error (result);
}

juce::var DawBridge::newFromTemplate (const juce::File& folder, const juce::String& source)
{
    const auto isUser = source.startsWith ("user:");
    const auto* builtIn = isUser ? nullptr : daw::templates::findBuiltIn (source.fromFirstOccurrenceOf ("builtin:", false, false));
    juce::ValueTree saved;

    if (isUser)
    {
        saved = daw::templates::readUser (source.fromFirstOccurrenceOf ("user:", false, false));
        if (! saved.isValid())
            return error ("Couldn't read that template.");
    }
    else if (builtIn == nullptr)
        return error ("There is no such template.");

    engine.stop();
    auto result = project.createNew (folder, saved);

    if (result.isEmpty())
    {
        if (builtIn != nullptr)
            applyBuiltInTemplate (*builtIn);
        setMode (true); // a template with no tracks still gets the first one
        result = project.save();
    }

    peakCache.clear();
    rememberProject();
    sessionChanged = true;
    return error (result);
}

juce::var DawBridge::saveProjectAs (const juce::File& folder)
{
    auto result = project.saveAs (folder);
    rememberProject();
    sessionChanged = true;
    return error (result);
}

namespace
{
    // The file's length in seconds, from its header (no decoding), or a message saying why
    // it can't be read.
    std::variant<double, juce::String> readAudioLength (const juce::File& file)
    {
        if (! file.existsAsFile())
            return juce::String ("Couldn't find " + file.getFullPathName() + ".");

        juce::AudioFormatManager formats;
        formats.registerBasicFormats();
        const std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));

        if (reader == nullptr)
            return juce::String ("Couldn't open " + file.getFileName() + ". Try a WAV, AIFF, FLAC, Ogg, MP3 or M4A/MP4 file.");
        if (reader->sampleRate <= 0.0 || reader->lengthInSamples <= 0)
            return juce::String (file.getFileName() + " is empty.");
        if ((double) reader->lengthInSamples / reader->sampleRate > maxImportMinutes * 60.0)
            return juce::String (file.getFileName() + " is longer than " + juce::String ((int) maxImportMinutes) + " minutes.");

        return (double) reader->lengthInSamples / reader->sampleRate;
    }

    juce::String getAudioFilePatterns()
    {
        juce::AudioFormatManager formats;
        return micfx::audioimport::wildcard();
    }
}

juce::var DawBridge::importAudio (const juce::File& picked, int trackId, double start, bool match, bool continueStep)
{
    // An MP4, M4A or other file JUCE can't open here is decoded to a WAV first (see AudioImport.h).
    juce::String unreadable;
    const auto file = micfx::audioimport::makeReadable (picked, unreadable);
    if (file == juce::File())
        return error (unreadable);

    // Check the file before copying it anywhere. Only the header is read: the audio
    // itself loads in the background (AudioPool), so a long song doesn't freeze the app.
    const auto length = readAudioLength (file);
    if (const auto* message = std::get_if<juce::String> (&length))
        return error (*message);

    const auto source = project.isOpen() ? project.importAudio (file) : file;
    if (! source.existsAsFile())
        return error ("Couldn't copy " + file.getFileName() + " into the project's Audio folder.");

    auto& undo = edit.getUndoManager();
    if (! continueStep)
        undo.beginNewTransaction ("Import " + file.getFileName());

    if (! edit.getTrack (trackId).isValid())
        trackId = (int) edit.addTrack (file.getFileNameWithoutExtension())[ids::id];

    if (start < 0.0)
        start = (double) engine.getPosition() / engine.getSampleRate();
    start = juce::jmax (0.0, start);

    // A loop: on the nearest bar, at the project's tempo.
    const auto tempo = edit.getTempoMap();
    const auto perBar = edit.getBeatsPerBar();
    const auto loop = match ? daw::loops::findLoop (file, perBar) : std::nullopt;
    if (loop)
        start = tempo.toSeconds (juce::jmax (0.0, std::round (tempo.toBeats (start) / perBar) * perBar));

    const auto clip = edit.addClip (trackId, source, start, std::get<double> (length));
    sessionChanged = true;

    if (! clip.isValid())
        return error ("Couldn't add " + file.getFileName() + " to the track.");

    if (loop)
        edit.setClipMusical ((int) clip[ids::id], true, loop->bpm);

    auto reply = object ({ { "ok", true }, { "error", juce::String() }, { "track", trackId }, { "clip", clip[ids::id] },
                           { "start", start }, { "file", source.getFullPathName() }, { "length", number (clip, ids::length) } });
    if (loop)
    {
        reply.getDynamicObject()->setProperty ("loop", object ({ { "from", std::round (loop->bpm * 10.0) / 10.0 },
                                                                 { "to", std::round (tempo.getBpmAt (start) * 10.0) / 10.0 },
                                                                 { "bars", loop->bars }, { "found", loop->from } }));
    }
    return reply;
}

juce::var DawBridge::importMidi (const juce::File& file, int trackId, double start)
{
    daw::midifile::Song song;
    juce::String reason;
    if (! daw::midifile::read (file, song, reason))
        return error (reason);

    auto& host = processor.getPluginHost();
    const auto keys = host.findInstrument ("builtin:keys").value_or (daw::instruments::getDefault());
    const auto drums = host.findInstrument ("builtin:beat").value_or (keys);

    edit.getUndoManager().beginNewTransaction ("Import MIDI");
    if (start < 0.0)
        start = (double) engine.getPosition() / engine.getSampleRate();

    const auto placed = daw::midifile::addToEdit (edit, song, start, trackId, { keys, drums }, file.getFileNameWithoutExtension());
    if (placed.clips.isEmpty())
        return error ("Couldn't add " + file.getFileName() + " to the project.");

    // The same tempo map the clips were placed on (an empty project took the file's tempo).
    const auto clip = edit.getClip (placed.clips.getFirst());
    auto reply = object ({ { "ok", true }, { "error", juce::String() }, { "track", placed.tracks.getFirst() }, { "clip", placed.clips.getFirst() },
                           { "start", number (clip, ids::start) }, { "parts", (int) song.parts.size() } });
    if (placed.tempo > 0.0)
        reply.getDynamicObject()->setProperty ("tempo", std::round (placed.tempo * 10.0) / 10.0);
    return reply;
}

juce::var DawBridge::addStemTracks (const juce::ValueTree& clip, int trackId,
                                    const std::vector<juce::File>& files)
{
    if (files.size() < (size_t) stems::numStems)
        return error ("The split didn't make any stems.");

    for (const auto& file : files)
        if (! file.existsAsFile())
            return error ("A stem file is missing: " + file.getFullPathName());

    auto& undo = edit.getUndoManager();
    undo.beginNewTransaction ("Split into stems");

    // Right under the song's track (or at the end if it has gone), vocals first.
    const auto tracks = edit.getTracks();
    auto index = tracks.size();
    for (int i = 0; i < tracks.size(); ++i)
        if ((int) tracks[i][ids::id] == trackId)
            index = i + 1;

    juce::Array<juce::var> added;
    for (const auto stem : { stems::Stem::vocals, stems::Stem::drums, stems::Stem::bass, stems::Stem::guitar, stems::Stem::piano, stems::Stem::other })
    {
        if ((size_t) stem >= files.size())
            continue; // a four-stem split has no guitar or piano

        const auto track = edit.addTrack (stems::stemNames[(size_t) stem], index++);
        const auto id = (int) track[ids::id];
        auto copy = edit.addClip (id, files[(size_t) stem], number (clip, ids::start), number (clip, ids::length),
                                  number (clip, ids::offset));
        if (! copy.isValid())
            continue;

        edit.setClipGain ((int) copy[ids::id], (float) number (clip, ids::gain));
        edit.setClipFades ((int) copy[ids::id], number (clip, ids::fadeIn), number (clip, ids::fadeOut));
        added.add (id);
    }

    // The stems replace the song, so stop it playing on top of them.
    if (const auto original = edit.getClip ((int) clip[ids::id]); original.isValid())
        edit.setClipMute ((int) clip[ids::id], true);

    sessionChanged = true;
    return object ({ { "ok", true }, { "error", juce::String() }, { "tracks", added } });
}

juce::var DawBridge::addLoopTracks (const std::vector<LoopLayer>& layers, double loopSeconds, int repeats, double bpm, int beatsPerBar)
{
    if (layers.empty() || loopSeconds <= 0.0)
        return error ("There's no loop to send.");

    for (const auto& layer : layers)
        if (! layer.file.existsAsFile())
            return error ("A loop file is missing: " + layer.file.getFullPathName());

    auto& undo = edit.getUndoManager();
    undo.beginNewTransaction ("Add loop tracks");

    // Bars line up with the loop when it was recorded to a tempo.
    if (bpm > 0.0)
    {
        edit.setTempo (bpm);
        edit.setBeatsPerBar (juce::jlimit (2, 12, beatsPerBar));
    }

    repeats = juce::jlimit (1, 64, repeats);
    juce::Array<juce::var> added;
    int number = 1;

    for (const auto& layer : layers)
    {
        const auto source = project.isOpen() ? project.importAudio (layer.file) : layer.file;
        if (! source.existsAsFile())
            return error ("Couldn't copy " + layer.file.getFileName() + " into the project's Audio folder.");

        const auto id = (int) edit.addTrack ("Loop " + juce::String (number++))[ids::id];

        for (int pass = 0; pass < repeats; ++pass)
        {
            const auto clip = edit.addClip (id, source, pass * loopSeconds, loopSeconds);
            if (clip.isValid() && std::abs (layer.gainDecibels) > 0.01f)
                edit.setClipGain ((int) clip[ids::id], layer.gainDecibels);
        }

        if (layer.muted)
            edit.setTrackMute (id, true);
        added.add (id);
    }

    sessionChanged = true;
    return object ({ { "ok", true }, { "error", juce::String() }, { "tracks", added } });
}

juce::var DawBridge::addSingAlongTracks (const std::vector<SingAlongRow>& rows)
{
    if (rows.empty())
        return error ("There's nothing in the sing-along list to open.");

    for (const auto& row : rows)
        if (! row.file.existsAsFile())
            return error ("A file is missing: " + row.file.getFullPathName());

    edit.getUndoManager().beginNewTransaction ("Open the sing-along session");
    juce::Array<juce::var> added;

    for (const auto& row : rows)
    {
        const auto source = project.isOpen() ? project.importAudio (row.file) : row.file;
        if (! source.existsAsFile())
            return error ("Couldn't copy " + row.file.getFileName() + " into the project's Audio folder.");

        const auto id = (int) edit.addTrack (row.name)[ids::id];
        // A take can start a hair before zero (latency compensation): trim its head.
        const auto offset = juce::jmax (0.0, -row.startSeconds);
        const auto clip = edit.addClip (id, source, juce::jmax (0.0, row.startSeconds), row.lengthSeconds - offset, offset);
        if (clip.isValid() && std::abs (row.gainDecibels) > 0.01f)
            edit.setClipGain ((int) clip[ids::id], row.gainDecibels);
        if (row.muted)
            edit.setTrackMute (id, true);
        added.add (id);
    }

    sessionChanged = true;
    return object ({ { "ok", true }, { "error", juce::String() }, { "tracks", added } });
}

juce::var DawBridge::editTimeRange (const juce::var& args)
{
    const auto action = args["action"].toString();
    const auto start = juce::jmax (0.0, (double) args.getProperty ("start", 0.0));
    const auto end = (double) args.getProperty ("end", 0.0);
    const auto length = end - start;
    if (length < daw::Edit::minClipSeconds)
        return error ("Mark a range first: drag with the Range tool (2).");

    // The tracks it covers: those named, or every track for the commands that move time.
    const auto wholeSong = action == "deleteTime" || action == "insertSilence";
    std::set<int> covered;
    if (const auto* list = args["tracks"].getArray(); list != nullptr && ! wholeSong)
        for (const auto& id : *list)
            covered.insert ((int) id);
    juce::Array<juce::ValueTree> tracks;
    for (const auto& track : edit.getTracks())
        if (covered.empty() || covered.count ((int) track[ids::id]) > 0)
            tracks.add (track);

    const auto clipsOf = [] (const juce::ValueTree& track)
    {
        std::vector<int> found;
        for (const auto& child : track)
            if (child.hasType (ids::CLIP))
                found.push_back ((int) child[ids::id]);
        return found;
    };
    const auto clipStart = [this] (int id) { return (double) edit.getClip (id)[ids::start]; };
    const auto clipEnd = [this] (int id) { const auto c = edit.getClip (id); return (double) c[ids::start] + (double) c[ids::length]; };
    const auto eps = 1e-6;

    // Cuts every clip on the covered tracks that crosses `time`.
    const auto splitAt = [&] (double time)
    {
        for (const auto& track : tracks)
            for (const auto id : clipsOf (track))
                if (clipStart (id) < time - eps && clipEnd (id) > time + eps)
                    edit.splitClip (id, time);
    };
    // Removes what lies between from and to on the covered tracks (cutting at both ends first).
    const auto clear = [&] (double from, double to)
    {
        splitAt (from);
        splitAt (to);
        for (const auto& track : tracks)
            for (const auto id : clipsOf (track))
                if (clipStart (id) >= from - eps && clipEnd (id) <= to + eps)
                    edit.removeClip (id);
    };
    juce::Array<juce::var> made;
    if (action == "split")
    {
        splitAt (start);
        splitAt (end);
    }
    else if (action == "delete")
    {
        clear (start, end);
    }
    else if (action == "duplicate")
    {
        splitAt (start);
        splitAt (end);
        std::vector<int> inside;
        for (const auto& track : tracks)
            for (const auto id : clipsOf (track))
                if (clipStart (id) >= start - eps && clipEnd (id) <= end + eps)
                    inside.push_back (id);
        clear (end, end + length);
        for (const auto id : inside)
        {
            const auto copy = edit.duplicateClip (id);
            if (copy >= 0)
            {
                edit.moveClip (copy, clipStart (id) + length);
                made.add (copy);
            }
        }
    }
    else if (action == "deleteTime")
    {
        edit.deleteTime (start, end); // automation, tempo points and chords go along (see Edit::rearrange)
    }
    else if (action == "insertSilence")
    {
        edit.insertTime (start, length);
    }
    else
    {
        return error ("Unknown range command: " + action);
    }

    sessionChanged = true;
    return object ({ { "ok", true }, { "error", juce::String() }, { "clips", made } });
}

juce::var DawBridge::handleStems (const juce::var& args)
{
    const auto action = args["action"].toString();

    if (action == "cancel")
    {
        if (stemJob != nullptr)
            stemJob->cancel = true;
        return error ({});
    }

    if (stemJob != nullptr)
        return error ("A song is already splitting into stems.");
    if (! stems::Model::isBuiltIn())
        return error ("This build of MicFX doesn't include the stem splitter.");

    const auto clip = edit.getClip (arg (args, "id", -1));
    if (! clip.isValid())
        return error ("Select the song's clip first.");

    const juce::File source (clip[ids::file].toString());
    if (! source.existsAsFile())
        return error ("Couldn't find " + source.getFullPathName() + ".");

    auto job = std::make_shared<StemJob>();
    job->clip = clip.createCopy();
    job->trackId = (int) clip.getParent()[ids::id];
    job->quality = stems::getQualityFromKey (args["quality"].toString());
    stemJob = job;

    const auto folder = getRecordingFolder();
    const auto name = source.getFileNameWithoutExtension();

    juce::Thread::launch ([job, source, folder, name]
    {
        const auto progress = [job] (double p) { job->progress = p; return ! job->cancel.load(); };
        auto& result = job->result;
        auto loaded = stems::loadBest ([job] (stems::LoadPhase phase)
                                       {
                                           job->phase = phase == stems::LoadPhase::downloading ? StemJob::downloading : StemJob::loading;
                                           job->progress = 0.0;
                                       },
                                       progress, job->quality);
        const auto separator = loaded.separator;
        job->gpu = loaded.gpu;
        job->note = loaded.note;
        result.error = loaded.error;
        result.cancelled = loaded.cancelled;

        if (separator != nullptr && ! job->cancel.load())
        {
            // The GPU takes one segment at a time; two workers keep it fed while the other
            // prepares or finishes a segment. On the CPU every core works on its own chunk.
            stems::Settings settings;
            settings.threads = job->gpu || job->quality == stems::Quality::best ? 2 : 0; // Best holds four models per thread

            job->phase = StemJob::splitting;
            job->progress = 0.0;
            job->splitStartedMs = (juce::int64) juce::Time::getMillisecondCounter();
            result = stems::split (source, folder, name, separator, progress, settings);
        }

        result.cancelled = result.cancelled || job->cancel.load();
        job->finished = true;
    });

    return error ({});
}

// The "rebalance" command; args.action is one of:
//   info    { id } -> { ok, stems: [names], quality, gains: [dB] (as last applied, else zeros),
//                       rebalanced, cached: { "4": bool, "6": bool, "best": bool } }
//   start   { id, quality: "4" | "6" | "best", gains: [dB per stem] } -> separates the clip's file
//           unless its stems are cached, mixes them at those levels and swaps the clip's file for the
//           mix (one undo step). Events "dawRebalance": { state: downloading | loading | splitting |
//           mixing | done | error | cancelled, progress, gpu, clip }.
//   reset   { id } -> back to the original file
//   cancel
juce::var DawBridge::handleRebalance (const juce::var& args)
{
    const auto action = args["action"].toString();

    if (action == "cancel")
    {
        if (stemJob != nullptr)
            stemJob->cancel = true;
        return error ({});
    }

    const auto clip = edit.getClip (arg (args, "id", -1));
    if (! clip.isValid() || daw::Edit::isMidiClip (clip))
        return error ("Select an audio clip first.");

    const auto original = daw::Edit::getRebalanceOriginal (clip);

    if (action == "reset")
    {
        if (! clip.hasProperty (ids::rebalanceFrom))
            return error ("This clip isn't rebalanced.");
        if (! original.existsAsFile())
            return error ("The original file is missing: " + original.getFullPathName());

        edit.getUndoManager().beginNewTransaction ("Reset rebalance");
        edit.resetClipRebalance ((int) clip[ids::id]);
        sessionChanged = true;
        return error ({});
    }

    if (action == "info")
    {
        const auto saved = juce::JSON::parse (clip[ids::rebalance].toString());
        auto quality = stems::getQualityFromKey (saved["quality"].toString());
        juce::Array<juce::var> names, gains;
        for (int s = 0; s < stems::maxStems; ++s)
            names.add (stems::stemNames[(size_t) s]);
        for (int s = 0; s < stems::maxStems; ++s)
            gains.add (saved["gains"].isArray() && s < saved["gains"].size() ? (double) saved["gains"][s] : 0.0);

        auto* cached = new juce::DynamicObject();
        if (original.existsAsFile())
            for (int q = 0; q < stems::numQualities; ++q)
                cached->setProperty (stems::qualityKeys[(size_t) q],
                                     ! stems::getCachedStems (stems::getCacheFolder (original, (stems::Quality) q), (stems::Quality) q).empty());

        return object ({ { "ok", true }, { "error", juce::String() }, { "stems", names }, { "gains", gains },
                         { "quality", stems::qualityKeys[(size_t) quality] }, { "rebalanced", clip.hasProperty (ids::rebalanceFrom) },
                         { "cached", juce::var (cached) }, { "builtIn", stems::Model::isBuiltIn() } });
    }

    if (action != "start")
        return error ("Unknown rebalance action.");

    if (stemJob != nullptr)
        return error ("A song is already splitting into stems.");
    if (! stems::Model::isBuiltIn())
        return error ("This build of MicFX doesn't include the stem splitter.");
    if (! original.existsAsFile())
        return error ("Couldn't find " + original.getFullPathName() + ".");

    auto job = std::make_shared<StemJob>();
    job->rebalance = true;
    job->clip = clip.createCopy();
    job->clipId = (int) clip[ids::id];
    job->trackId = (int) clip.getParent()[ids::id];
    job->quality = stems::getQualityFromKey (args["quality"].toString());
    job->original = original;

    const auto count = stems::getStemCount (job->quality);
    juce::Array<juce::var> gainList;
    for (int s = 0; s < count; ++s)
    {
        const auto gain = args["gains"].isArray() && s < args["gains"].size() ? (float) (double) args["gains"][s] : 0.0f;
        job->gains.push_back (juce::jlimit (-100.0f, 12.0f, gain));
        gainList.add (job->gains.back());
    }
    job->settings = juce::JSON::toString (object ({ { "quality", stems::qualityKeys[(size_t) job->quality] }, { "gains", gainList } }), true);

    job->mixed = getRecordingFolder().getNonexistentChildFile (juce::File::createLegalFileName (original.getFileNameWithoutExtension() + " (rebalanced)"), ".wav", false);
    stemJob = job;

    juce::Thread::launch ([job]
    {
        const auto progress = [job] (double p) { job->progress = p; return ! job->cancel.load(); };
        auto& result = job->result;
        const auto folder = stems::getCacheFolder (job->original, job->quality);
        auto files = stems::getCachedStems (folder, job->quality);

        if (files.empty())
        {
            auto loaded = stems::loadBest ([job] (stems::LoadPhase phase)
                                           {
                                               job->phase = phase == stems::LoadPhase::downloading ? StemJob::downloading : StemJob::loading;
                                               job->progress = 0.0;
                                           },
                                           progress, job->quality);
            job->gpu = loaded.gpu;
            job->note = loaded.note;
            result.error = loaded.error;
            result.cancelled = loaded.cancelled;

            if (loaded.separator != nullptr && ! job->cancel.load())
            {
                stems::Settings settings;
                settings.threads = job->gpu || job->quality == stems::Quality::best ? 2 : 0;
                job->phase = StemJob::splitting;
                job->progress = 0.0;
                job->splitStartedMs = (juce::int64) juce::Time::getMillisecondCounter();
                result = stems::splitToCache (job->original, job->quality, loaded.separator, progress, settings);
                files = result.files;
            }
        }

        if (result.error.isEmpty() && ! result.cancelled && ! job->cancel.load() && ! files.empty())
        {
            job->mixing = true;
            job->progress = 0.0;
            const auto problem = stems::mixStems (files, job->gains, job->mixed, progress);
            if (problem == "cancelled")
                result.cancelled = true;
            else
                result.error = problem;
        }

        result.cancelled = result.cancelled || job->cancel.load();
        job->finished = true;
    });

    return error ({});
}

void DawBridge::finishRebalance (StemJob& job)
{
    if (job.result.cancelled)
    {
        job.mixed.deleteFile();
        emit ("dawRebalance", object ({ { "state", "cancelled" }, { "clip", job.clipId } }));
        return;
    }
    if (job.result.error.isNotEmpty())
    {
        job.mixed.deleteFile();
        emit ("dawRebalance", object ({ { "state", "error" }, { "error", job.result.error }, { "clip", job.clipId } }));
        return;
    }

    if (! edit.getClip (job.clipId).isValid() || ! job.mixed.existsAsFile())
    {
        job.mixed.deleteFile();
        emit ("dawRebalance", object ({ { "state", "error" }, { "error", "The clip was removed while its stems were mixing." }, { "clip", job.clipId } }));
        return;
    }

    edit.getUndoManager().beginNewTransaction ("Rebalance");
    edit.setClipRebalance (job.clipId, job.mixed, job.original, job.settings);
    sessionChanged = true;

    const auto seconds = (juce::Time::getMillisecondCounter() - job.splitStartedMs.load()) / 1000.0;
    emit ("dawRebalance", object ({ { "state", "done" }, { "clip", job.clipId }, { "gpu", job.gpu.load() }, { "note", job.note },
                                    { "seconds", job.splitStartedMs.load() != 0 ? seconds : 0.0 } }));
}

//==============================================================================
namespace
{
    constexpr int maxBrowseEntries = 2000;

    bool isMidiFile (const juce::File& file)
    {
        return file.hasFileExtension ("mid;midi");
    }

    bool isAudioFile (const juce::File& file)
    {
        static const auto extensions = []
        {
            juce::AudioFormatManager formats;
            formats.registerBasicFormats();
            juce::StringArray list;
            for (const auto& extension : micfx::audioimport::extraExtensions())
                list.addIfNotAlreadyThere (extension);
            for (auto* format : formats)
                for (const auto& extension : format->getFileExtensions())
                    list.addIfNotAlreadyThere (extension.toLowerCase());
            return list;
        }();

        return extensions.contains (file.getFileExtension().toLowerCase());
    }
}

juce::var DawBridge::describePlaces() const
{
    juce::Array<juce::var> list;
    juce::StringArray seen;

    const auto add = [&] (const juce::String& name, const juce::File& folder, const juce::String& kind, bool removable)
    {
        if (! folder.isDirectory() || seen.contains (folder.getFullPathName()))
            return;
        seen.add (folder.getFullPathName());
        list.add (object ({ { "name", name }, { "path", folder.getFullPathName() }, { "kind", kind }, { "removable", removable } }));
    };

    if (project.isOpen())
        add ("This project", project.getAudioFolder(), "project", false);

    if (micfx::starter::ensure())
        add ("Starter sounds", micfx::starter::getFolder(), "starter", false);

    add ("Recordings", Recorder::getDefaultFolder(), "recordings", false);
    add ("Music", juce::File::getSpecialLocation (juce::File::userMusicDirectory), "music", false);
    add ("Downloads", juce::File::getSpecialLocation (juce::File::userHomeDirectory).getChildFile ("Downloads"), "downloads", false);
    add ("Desktop", juce::File::getSpecialLocation (juce::File::userDesktopDirectory), "desktop", false);

    for (const auto& path : juce::StringArray::fromLines (settings.getValue ("dawBrowserPlaces")))
        if (juce::File::isAbsolutePath (path))
            add (juce::File (path).getFileName(), juce::File (path), "folder", true);

    return object ({ { "ok", true }, { "error", juce::String() }, { "places", list } });
}

juce::var DawBridge::browseFolder (const juce::File& folder) const
{
    if (! folder.isDirectory())
        return error ("That folder isn't there any more.");

    juce::Array<juce::File> folders, files;
    bool truncated = false;

    for (const auto& entry : juce::RangedDirectoryIterator (folder, false, "*", juce::File::findFilesAndDirectories | juce::File::ignoreHiddenFiles))
    {
        if (folders.size() + files.size() >= maxBrowseEntries) { truncated = true; break; }

        const auto file = entry.getFile();
        if (file.getFileName().startsWithChar ('.'))
            continue;
        if (entry.isDirectory())
            folders.add (file);
        else if (isAudioFile (file) || isMidiFile (file))
            files.add (file);
    }

    const auto byName = [] (const juce::File& a, const juce::File& b) { return a.getFileName().compareNatural (b.getFileName()) < 0; };
    std::sort (folders.begin(), folders.end(), byName);
    std::sort (files.begin(), files.end(), byName);

    juce::Array<juce::var> folderList, fileList;
    for (const auto& f : folders)
        folderList.add (object ({ { "name", f.getFileName() }, { "path", f.getFullPathName() } }));
    for (const auto& f : files)
        fileList.add (object ({ { "name", f.getFileName() }, { "path", f.getFullPathName() }, { "size", (double) f.getSize() } }));

    return object ({ { "ok", true }, { "error", juce::String() }, { "path", folder.getFullPathName() }, { "name", folder.getFileName() },
                     { "folders", folderList }, { "files", fileList }, { "truncated", truncated } });
}

void DawBridge::loadPresetInto (int trackId, int presetIndex)
{
    const auto& presets = getPresets();
    if (! juce::isPositiveAndBelow (presetIndex, (int) presets.size()))
        return;

    const auto& preset = presets[(size_t) presetIndex];
    auto inserts = daw::Edit::getInserts (edit.getChannel (trackId));
    if (! inserts.isValid())
        return;

    // Replace the chain with the preset's switched-on modules, in its order (or Live
    // mode's standard order).
    inserts.removeAllChildren (&edit.getUndoManager());

    std::vector<fx::ModuleType> types;
    for (const auto* key : preset.order)
        if (const auto type = daw::Edit::moduleTypeFromKey (key); type.has_value() && std::find (types.begin(), types.end(), *type) == types.end())
            types.push_back (*type);
    for (int t = 0; t < fx::numModuleTypes; ++t)
        if (! fx::isLiveOnly ((fx::ModuleType) t) && std::find (types.begin(), types.end(), (fx::ModuleType) t) == types.end())
            types.push_back ((fx::ModuleType) t);

    for (const auto type : types)
    {
        auto module = fx::createModule (type);

        // Live mode defaults, then the preset's values.
        for (int v = 0; v < module->getNumValues(); ++v)
            for (const auto& [id, value] : preset.values)
                if (module->getValueId (v) == id)
                    module->getValue (v).store (value);

        // Reverb is on by default but at 0 mix it's inaudible; a preset's reverb counts.
        if (! module->isOn())
            continue;

        const auto insert = edit.addInsert (trackId, type);
        for (int v = 0; v < module->getNumValues(); ++v)
            edit.setInsertValue ((int) insert[ids::id], module->getValueId (v), module->getValue (v).load());
    }
}

juce::var DawBridge::addBouncedTrack (int sourceTrackId, const juce::File& file, double startSeconds)
{
    const auto source = edit.getTrack (sourceTrackId);
    if (! source.isValid())
        return error ("The track to bounce has gone.");

    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
    if (reader == nullptr || reader->lengthInSamples <= 0)
        return error ("The bounce didn't make any audio.");
    const auto seconds = (double) reader->lengthInSamples / reader->sampleRate;
    reader.reset();

    edit.getUndoManager().beginNewTransaction ("Bounce to a new track");

    const auto tracks = edit.getTracks();
    auto index = tracks.size();
    for (int i = 0; i < tracks.size(); ++i)
        if ((int) tracks[i][ids::id] == sourceTrackId)
            index = i + 1;

    const auto track = edit.addTrack (source[ids::name].toString() + " (bounced)", index);
    const auto id = (int) track[ids::id];
    if (source.hasProperty (ids::colour))
        edit.getTrack (id).setProperty (ids::colour, source[ids::colour], &edit.getUndoManager());
    edit.addClip (id, file, startSeconds, seconds);
    edit.setTrackMute (sourceTrackId, true);

    edit.getUndoManager().beginNewTransaction();
    sessionChanged = true;
    return object ({ { "ok", true }, { "error", juce::String() }, { "track", id } });
}

juce::var DawBridge::applyFreeze (int trackId, const juce::File& file, double startSeconds)
{
    if (! edit.getTrack (trackId).isValid())
        return error ("The track to freeze has gone.");

    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
    if (reader == nullptr || reader->lengthInSamples <= 0)
        return error ("The freeze didn't make any audio.");
    reader.reset();

    edit.getUndoManager().beginNewTransaction ("Freeze track");
    edit.freezeTrack (trackId, file, startSeconds);
    edit.getUndoManager().beginNewTransaction();
    sessionChanged = true;
    return object ({ { "ok", true }, { "error", juce::String() }, { "track", trackId } });
}

void DawBridge::startExport (const juce::var& args, const juce::File& destination)
{
    engine.captureInstrumentStates(); // the export loads its own instruments from these
    daw::Exporter::Settings exportSettings;
    exportSettings.sampleRate = engine.getSampleRate();
    exportSettings.bitDepth = arg (args, "bitDepth", 24);
    exportSettings.format = args["format"].toString();
    exportSettings.oggQuality = arg (args, "quality", 8);
    if (const int rate = arg (args, "sampleRate", 0); rate >= 8000 && rate <= 192000)
        exportSettings.sampleRate = rate;
    exportSettings.normalise = arg (args, "normalise", false);
    exportSettings.tail = arg (args, "tail", 2.0);

    if (arg (args, "loopOnly", false) && (bool) edit.getState().getProperty (ids::loopOn, false))
    {
        exportSettings.start = edit.getState()[ids::loopStart];
        exportSettings.end = edit.getState()[ids::loopEnd];
        exportSettings.tail = 0.0;
    }

    auto exporter = std::make_shared<daw::Exporter> (edit, exportSettings); // snapshot on this thread
    auto job = std::make_shared<ExportJob>();
    const auto stems = args["kind"].toString() == "stems";
    exportJob = job;

    juce::Thread::launch ([exporter, job, stems, destination]
    {
        const auto progress = [job] (double p) { job->progress = p; return ! job->cancel.load(); };
        job->result = stems ? exporter->exportStems (destination, progress) : exporter->exportMix (destination, progress);
        job->finished = true;
    });
}

//==============================================================================
void DawBridge::startAutoMix (const juce::File& reference)
{
    engine.captureInstrumentStates();
    auto job = std::make_shared<AutoMixJob>();
    job->reference = reference;

    // Snapshot on this thread. For a reference match only the mix is needed, without
    // a master EQ an earlier match added (the new one replaces it).
    std::shared_ptr<analysis::SessionAnalyser> analyser;
    if (reference == juce::File() && autoMixOptions.mode == analysis::MixMode::master)
    {
        // Master mode measures the mix as it plays, without the mastering chain an
        // earlier pass added (the new one replaces it).
        daw::Edit copy;
        copy.replaceState (edit.getState().createCopy());
        auto inserts = daw::Edit::getInserts (copy.getMaster());
        for (int i = inserts.getNumChildren(); --i >= 0;)
            for (auto type : { fx::ModuleType::masterEq, fx::ModuleType::multiband, fx::ModuleType::imager, fx::ModuleType::limiter,
                               fx::ModuleType::loudness })
                if (inserts.getChild (i)[ids::type].toString() == fx::getModuleKey (type))
                {
                    inserts.removeChild (i, nullptr);
                    break;
                }

        analyser = std::make_shared<analysis::SessionAnalyser> (copy, analysis::SessionAnalyser::Point::stem, true,
                                                                engine.getSampleRate(), false);
    }
    else if (reference == juce::File())
    {
        analyser = std::make_shared<analysis::SessionAnalyser> (edit, analysis::SessionAnalyser::Point::source, false,
                                                                engine.getSampleRate());
    }
    else
    {
        daw::Edit copy;
        copy.replaceState (edit.getState().createCopy());
        auto inserts = daw::Edit::getInserts (copy.getMaster());
        for (int i = inserts.getNumChildren(); --i >= 0;)
            if (inserts.getChild (i)[ids::type].toString() == fx::getModuleKey (fx::ModuleType::paraEq))
            {
                inserts.removeChild (i, nullptr);
                break;
            }

        analyser = std::make_shared<analysis::SessionAnalyser> (copy, analysis::SessionAnalyser::Point::stem, true,
                                                                engine.getSampleRate(), false);
    }

    if (reference == juce::File() && autoMixOptions.phase
        && (autoMixOptions.mode == analysis::MixMode::mix || autoMixOptions.mode == analysis::MixMode::fit))
    {
        job->session = edit.getState().createCopy();
        for (const auto& track : edit.getTracks())
        {
            const auto byName = analysis::guessRoleFromName (track[ids::name].toString());
            if (track.hasProperty (ids::mixRole))
                job->knownRoles[(int) track[ids::id]] = analysis::getRoleFromKey (track[ids::mixRole].toString());
            else if (byName.has_value())
                job->knownRoles[(int) track[ids::id]] = *byName;
        }
    }

    autoMixJob = job;

    juce::Thread::launch ([analyser, job, cache = profileCache]
    {
        const auto reading = job->reference != juce::File();
        const auto measuring = job->session.isValid();
        const auto progress = [job, reading, measuring] (double p) { job->progress = reading ? 0.5 * p : measuring ? 0.9 * p : p; return ! job->cancel.load(); };
        job->result = analyser->run (progress, cache.get());

        if (measuring && ! job->result.cancelled)
        {
            job->alignments = analysis::measureAlignments (job->session, job->knownRoles, [job] { return ! job->cancel.load(); });
            job->result.cancelled = job->cancel.load();
            job->progress = 1.0;
        }

        if (reading && ! job->result.cancelled)
        {
            job->progress = 0.6;
            job->referenceProfile = analysis::analyseFile (job->reference, [job] { return ! job->cancel.load(); });
            job->result.cancelled = job->cancel.load();
        }

        job->finished = true;
    });
}

// Split a full song into stems before Auto Mix listens: the first track tagged (or
// named) instrumental with one audio clip playing. Returns false when there's nothing
// to split (Auto Mix then listens at once).
bool DawBridge::startAutoMixSplit()
{
    if (stemJob != nullptr)
    {
        autoMixSplitNote = "A song is already splitting into stems: Auto Mix listened without splitting.";
        return false;
    }

    juce::ValueTree song;
    int candidates = 0;
    for (const auto& track : edit.getTracks())
    {
        const auto role = track.hasProperty (ids::mixRole) ? analysis::getRoleFromKey (track[ids::mixRole].toString())
                                                           : analysis::guessRoleFromName (track[ids::name].toString()).value_or (analysis::Role::other);
        if (role != analysis::Role::backing || daw::Edit::isMidiTrack (track))
            continue;

        juce::ValueTree playing;
        int count = 0;
        for (const auto& child : track)
            if (child.hasType (ids::CLIP) && ! (bool) child.getProperty (ids::mute, false))
                playing = child, ++count;

        if (count == 1)
        {
            ++candidates;
            if (! song.isValid())
                song = playing;
        }
    }

    if (! song.isValid())
    {
        autoMixSplitNote = "Nothing to split: tag a track holding the whole song (one clip) as Backing track (karaoke).";
        return false;
    }
    if (! stems::Model::isBuiltIn())
    {
        autoMixSplitNote = "This build of MicFX doesn't include the stem splitter: Auto Mix listened without splitting.";
        return false;
    }

    auto args = object ({ { "action", "split" }, { "id", (int) song[ids::id] } });
    if (const auto started = handleStems (args); ! (bool) started["ok"])
    {
        autoMixSplitNote = "Couldn't split: " + started["error"].toString();
        return false;
    }

    stemJob->autoMix = true;
    if (candidates > 1)
        autoMixSplitNote = "Split the first instrumental only. Split the others from their clips, then listen again.";
    emit ("dawAutoMix", object ({ { "state", "splitting" }, { "phase", (int) StemJob::loading }, { "progress", 0.0 } }));
    return true;
}

void DawBridge::finishAutoMixSplit (StemJob& job)
{
    if (job.result.cancelled)
    {
        emit ("dawAutoMix", object ({ { "state", "cancelled" } }));
        return;
    }
    if (job.result.error.isNotEmpty())
    {
        emit ("dawAutoMix", object ({ { "state", "error" }, { "error", "Couldn't split the song: " + job.result.error } }));
        return;
    }

    const auto added = addStemTracks (job.clip, job.trackId, job.result.files);
    if (! (bool) added["ok"])
    {
        emit ("dawAutoMix", object ({ { "state", "error" }, { "error", added["error"] } }));
        return;
    }

    // Tag the stems: the song's own vocals become background vocals under yours (a guide
    // to sing along to); drums, bass and the rest by name. The song itself, now muted, is
    // left as it is.
    for (const auto& id : *added["tracks"].getArray())
    {
        auto track = edit.getTrack ((int) id);
        const auto role = analysis::guessRoleFromName (track[ids::name].toString()).value_or (analysis::Role::instrument);
        track.setProperty (ids::mixRole, analysis::getRoleKey (role == analysis::Role::voice ? analysis::Role::backingVocal : role), nullptr);
    }
    if (auto song = edit.getTrack (job.trackId); song.isValid())
        song.setProperty (ids::mixRole, analysis::getRoleKey (analysis::Role::other), nullptr);

    autoMixSplitNote = "Split " + job.clip[ids::name].toString().quoted() + " into vocals, drums, bass and other, and muted the song.";
    startAutoMix ({});
}

void DawBridge::replanAutoMix()
{
    if (! autoMixAnalysis.has_value())
        return;

    // A volume Auto Mix set last time is planned again from where it started.
    std::map<int, float> volumes;
    for (const auto& track : edit.getTracks())
        volumes[(int) track[ids::id]] = getAutoMixBaseVolume ((int) track[ids::id], track.getProperty (ids::volume, 0.0f));

    auto options = autoMixOptions;
    options.tempo = edit.getTempo();
    for (const auto& track : edit.getTracks())
    {
        const auto id = (int) track[ids::id];
        options.trackNames[id] = track[ids::name].toString();
        if (daw::Edit::isMidiTrack (track))
            options.midiTracks.insert (id);
        else if (hasStereoImage (track))
            options.stereoTracks.insert (id);

        options.currentPhase[id] = { daw::Edit::getPolarity (track), daw::Edit::getNudge (track) };
        if (track.hasProperty (ids::mixPriority))
            options.priorities[id] = analysis::getPriorityFromKey (track[ids::mixPriority].toString());

        // Pans you set stay; the ones Auto Mix set last time are planned again.
        const auto pan = (float) track.getProperty (ids::pan, 0.0f);
        if (const auto it = autoMixPans.find (id); it == autoMixPans.end() || std::abs (it->second - pan) > 0.01f)
            options.currentPans[id] = pan;

        for (const auto& insert : daw::Edit::getInserts (track))
            for (int type = 0; type < fx::numModuleTypes; ++type)
                if (insert[ids::type].toString() == fx::getModuleKey ((fx::ModuleType) type))
                    options.existingInserts[id].push_back ((fx::ModuleType) type);
    }

    options.alignments = autoMixAlignments;

    // Volume lanes you drew stay (mix by section doesn't add to them). While a plan is being
    // tried, the lanes on the tracks are its own.
    if (! autoMixApplied)
        for (const auto& track : edit.getTracks())
            if (track.hasProperty (ids::ride))
                options.drawnRides.insert ((int) track[ids::id]);

    // The song's sections, for the master's section moves.
    for (const auto& section : edit.getSongSections())
        options.sections.push_back ({ (double) section[ids::time], (double) section.getProperty (ids::length, 0.0),
                                      section[ids::section].toString(), section[ids::name].toString() });

    // The shared reverb: the first return with a reverb on it.
    for (const auto& ret : edit.getReturns())
    {
        for (const auto& insert : daw::Edit::getInserts (ret))
            if (insert[ids::type].toString() == fx::getModuleKey (fx::ModuleType::reverb))
                options.reverbReturn = (int) ret[ids::id];
        if (options.reverbReturn != 0)
            break;
    }

    autoMixPlan = analysis::planMix (*autoMixAnalysis, autoMixRoles, volumes,
                                     (float) edit.getMaster().getProperty (ids::volume, 0.0f), autoMixStyle, options);

    // What listening to the result found (for this style and mode).
    if (autoMixCorrection.has_value() && autoMixCorrection->style == autoMixStyle && autoMixCorrection->mode == autoMixOptions.mode)
        analysis::applyCorrection (autoMixPlan, *autoMixCorrection, autoMixRoles, volumes,
                                   (float) edit.getMaster().getProperty (ids::volume, 0.0f), getAutoMixApplyOptions());

    autoMixDirty = true;
    saveAutoMixState();
}

// Listen and correct: writes the plan into a copy of the session, renders it once and
// corrects the levels it measures (MixCorrect.h), on a background thread. The panel shows
// the plan meanwhile; it's planned again with the corrections when they're in.
void DawBridge::startAutoMixCheck()
{
    if (autoMixJob != nullptr || autoMixPlan.moves.empty() || autoMixReference
        || (autoMixOptions.mode != analysis::MixMode::mix && autoMixOptions.mode != analysis::MixMode::fit))
        return;

    engine.captureInstrumentStates();
    auto job = std::make_shared<AutoMixJob>();
    job->check = true;

    auto apply = getAutoMixApplyOptions();
    for (const auto& track : edit.getTracks())
    {
        const auto id = (int) track[ids::id];
        const auto current = (float) track.getProperty (ids::volume, 0.0f);
        if (const auto base = getAutoMixBaseVolume (id, current); std::abs (base - current) > 0.001f)
            apply.baseVolumes[id] = base;
    }

    auto options = autoMixOptions;
    options.tempo = edit.getTempo();
    autoMixJob = job;
    emit ("dawAutoMix", object ({ { "state", "analysing" }, { "progress", 0.0 } }));

    juce::Thread::launch ([job, session = edit.getState().createCopy(), plan = autoMixPlan, roles = autoMixRoles, style = autoMixStyle,
                           options, apply, rate = engine.getSampleRate(), cache = profileCache]
    {
        job->correction = analysis::listenAndCorrect (session, plan, roles, style, options, apply, rate, cache.get(),
                                                      [job] (double p) { job->progress = p; return ! job->cancel.load(); });
        job->finished = true;
    });
}

//==============================================================================
// The review list: ticks, sliders and the plan, kept with the project.
float DawBridge::getAutoMixBaseVolume (int trackId, float current) const
{
    const auto applied = autoMixAppliedVolumes.find (trackId);
    const auto base = autoMixBaseVolumes.find (trackId);
    if (applied != autoMixAppliedVolumes.end() && base != autoMixBaseVolumes.end() && std::abs (applied->second - current) < 0.01f)
        return base->second;
    return current;
}

bool DawBridge::isAutoMixTicked (const analysis::MixMove& move) const
{
    const auto found = autoMixTicks.find (move.key);
    return found != autoMixTicks.end() ? found->second : ! move.taste;
}

analysis::ApplyOptions DawBridge::getAutoMixApplyOptions() const
{
    analysis::ApplyOptions options;
    options.amount = autoMixAmount;
    options.groups = autoMixGroups;
    for (const auto& move : autoMixPlan.moves)
        if (! isAutoMixTicked (move))
            options.off.insert (move.key);
    return options;
}

void DawBridge::readAutoMixAudition (const juce::var& args)
{
    if (auto* ticks = args["ticks"].getDynamicObject())
    {
        autoMixTicks.clear();
        for (const auto& property : ticks->getProperties())
            autoMixTicks[property.name.toString()] = (bool) property.value;
    }
    if (auto* groups = args["groups"].getDynamicObject())
        for (int i = 0; i < analysis::numMixGroups; ++i)
            if (groups->hasProperty (analysis::getGroupKey ((analysis::MixGroup) i)))
                autoMixGroups[(size_t) i] = juce::jlimit (0.0f, 1.0f, (float) groups->getProperty (analysis::getGroupKey ((analysis::MixGroup) i)));
    if (args.hasProperty ("amount"))
        autoMixAmount = juce::jlimit (0.0f, 1.0f, (float) args["amount"]);
}

juce::var DawBridge::applyAutoMix (bool replace)
{
    auto& undo = edit.getUndoManager();
    if (autoMixPlan.moves.empty())
        return error ("Nothing to apply yet.");

    // Writing it again replaces what it wrote before (one undo step), whatever was ticked then.
    if ((replace || autoMixApplied) && undo.getUndoDescription() == autoMixUndoName)
        undo.undo();

    auto options = getAutoMixApplyOptions();
    std::map<int, float> base;
    for (const auto& track : edit.getTracks())
    {
        const auto id = (int) track[ids::id];
        const auto current = (float) track.getProperty (ids::volume, 0.0f);
        base[id] = getAutoMixBaseVolume (id, current);
        if (std::abs (base[id] - current) > 0.001f)
            options.baseVolumes[id] = base[id]; // a plan written before the project was reopened: start from where it began
    }

    analysis::applyMix (edit, autoMixPlan, options);

    autoMixBaseVolumes = base;
    autoMixAppliedVolumes.clear();
    for (const auto& track : edit.getTracks())
        autoMixAppliedVolumes[(int) track[ids::id]] = track.getProperty (ids::volume, 0.0f);

    autoMixPans.clear();
    for (const auto& move : autoMixPlan.moves)
        if (options.off.count (move.key) == 0 && ! move.insert.has_value() && move.values.count ("pan") > 0)
            if (const auto track = edit.getTrack (move.trackId); track.isValid())
                autoMixPans[move.trackId] = track.getProperty (ids::pan, 0.0f);

    autoMixApplied = true;
    autoMixDirty = false;
    saveAutoMixState();
    return error ({});
}

void DawBridge::clearAutoMix()
{
    autoMixPlan = {};
    autoMixAnalysis.reset();
    autoMixTicks.clear();
    autoMixGroups.fill (1.0f);
    autoMixAmount = 1.0f;
    autoMixApplied = false;
    autoMixDirty = false;
    autoMixBaseVolumes.clear();
    autoMixAppliedVolumes.clear();
    autoMixPans.clear();
    autoMixReference = false;
    autoMixReferenceName = {};
    autoMixSaved = {};
    edit.getState().removeProperty (ids::autoMixAudition, nullptr);
}

void DawBridge::saveAutoMixState()
{
    if (autoMixPlan.moves.empty())
        return;

    const auto toObject = [] (const auto& map, auto convert)
    {
        auto* o = new juce::DynamicObject();
        for (const auto& [key, value] : map)
            o->setProperty (juce::String (key), convert (value));
        return juce::var (o);
    };
    const auto asVar = [] (auto value) { return juce::var (value); };

    auto* groups = new juce::DynamicObject();
    for (int i = 0; i < analysis::numMixGroups; ++i)
        groups->setProperty (analysis::getGroupKey ((analysis::MixGroup) i), autoMixGroups[(size_t) i]);

    const auto saved = juce::JSON::toString (object ({
        { "plan", analysis::planToVar (autoMixPlan) },
        { "style", styleKey (autoMixStyle) }, { "mode", analysis::getModeKey (autoMixOptions.mode) },
        { "focus", autoMixOptions.focusTrackId }, { "masterTemplate", autoMixOptions.masterTemplate },
        { "masterLufs", autoMixOptions.masterLufs },
        { "reference", autoMixReference }, { "referenceName", autoMixReferenceName },
        { "ticks", toObject (autoMixTicks, asVar) }, { "groups", juce::var (groups) }, { "amount", autoMixAmount },
        { "base", toObject (autoMixBaseVolumes, asVar) }, { "applied", toObject (autoMixAppliedVolumes, asVar) } }), true);

    autoMixSaved = saved;
    edit.getState().setProperty (ids::autoMixAudition, saved, nullptr);
}

// The plan the project was saved with (when the project isn't the one it was made in, or it
// was opened anew). Nothing was listened to, so it can be ticked and applied but not planned again.
void DawBridge::restoreAutoMixState()
{
    const auto saved = edit.getState()[ids::autoMixAudition].toString();
    if (saved == autoMixSaved)
        return;

    autoMixSaved = saved;
    autoMixPlan = {};
    autoMixAnalysis.reset();
    autoMixRoles.clear();
    autoMixTicks.clear();
    autoMixGroups.fill (1.0f);
    autoMixAmount = 1.0f;
    autoMixApplied = false;
    autoMixDirty = false;
    autoMixBaseVolumes.clear();
    autoMixAppliedVolumes.clear();
    autoMixPans.clear();
    autoMixReference = false;
    autoMixReferenceName = {};

    const auto data = juce::JSON::parse (saved);
    if (! analysis::planFromVar (data["plan"], autoMixPlan))
    {
        autoMixPlan = {};
        return;
    }

    autoMixStyle = styleFromKey (data["style"].toString());
    autoMixOptions.mode = analysis::getModeFromKey (data["mode"].toString());
    autoMixOptions.focusTrackId = (int) data["focus"];
    autoMixOptions.masterTemplate = data["masterTemplate"].toString();
    if (data.hasProperty ("masterLufs"))
        autoMixOptions.masterLufs = (float) data["masterLufs"];
    autoMixReference = (bool) data["reference"];
    autoMixReferenceName = data["referenceName"].toString();
    autoMixAmount = juce::jlimit (0.0f, 1.0f, data.hasProperty ("amount") ? (float) data["amount"] : 1.0f);

    if (auto* ticks = data["ticks"].getDynamicObject())
        for (const auto& property : ticks->getProperties())
            autoMixTicks[property.name.toString()] = (bool) property.value;
    if (auto* groups = data["groups"].getDynamicObject())
        for (int i = 0; i < analysis::numMixGroups; ++i)
            if (groups->hasProperty (analysis::getGroupKey ((analysis::MixGroup) i)))
                autoMixGroups[(size_t) i] = juce::jlimit (0.0f, 1.0f, (float) groups->getProperty (analysis::getGroupKey ((analysis::MixGroup) i)));
    if (auto* base = data["base"].getDynamicObject())
        for (const auto& property : base->getProperties())
            autoMixBaseVolumes[property.name.toString().getIntValue()] = (float) property.value;
    if (auto* applied = data["applied"].getDynamicObject())
        for (const auto& property : applied->getProperties())
            autoMixAppliedVolumes[property.name.toString().getIntValue()] = (float) property.value;
}

// A track recorded in stereo: an input pair, or an audio file whose two sides differ
// (a dual-mono file is a mono part, and gets panned like one).
bool DawBridge::hasStereoImage (const juce::ValueTree& track)
{
    if (daw::Edit::getTrackInput (track).isStereo())
        return true;

    for (const auto& clip : track)
    {
        if (! clip.hasType (ids::CLIP) || daw::Edit::isMidiClip (clip))
            continue;
        const juce::File file (clip[ids::file].toString());
        const auto key = file.getFullPathName();
        if (key.isEmpty())
            continue;

        if (stereoFiles.count (key) == 0)
        {
            if (const auto audio = engine.getAudioPool().get (file))
                stereoFiles[key] = analysis::hasStereoImage (*audio);
            else
            {
                // Not decoded yet: the file's channels say (not remembered, so it's checked again once it is).
                juce::AudioFormatManager formats;
                formats.registerBasicFormats();
                if (std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file)); reader != nullptr && reader->numChannels > 1)
                    return true;
                continue;
            }
        }
        if (stereoFiles[key])
            return true;
    }
    return false;
}

void DawBridge::readAutoMixEffects (const juce::var& effects)
{
    if (! effects.isObject())
        return;

    const auto read = [&effects] (const char* key, bool& flag)
    {
        if (effects.hasProperty (key))
            flag = (bool) effects[key];
    };
    read ("eq", autoMixOptions.eq);
    read ("compressor", autoMixOptions.compressor);
    read ("deEsser", autoMixOptions.deEsser);
    read ("reverb", autoMixOptions.reverb);
    read ("saturation", autoMixOptions.saturation);
    read ("echo", autoMixOptions.echo);
    read ("exciter", autoMixOptions.exciter);
    read ("width", autoMixOptions.width);
    read ("normalize", autoMixOptions.normalize);
    read ("rides", autoMixOptions.rides);
    read ("colour", autoMixOptions.colour);
    read ("sends", autoMixOptions.sends);
    read ("throws", autoMixOptions.throws);
    read ("dynamicEq", autoMixOptions.dynamicEq);
    read ("transients", autoMixOptions.transients);
    read ("smooth", autoMixOptions.smooth);
    read ("pan", autoMixOptions.pan);
    read ("phase", autoMixOptions.phase);
    read ("sectionMoves", autoMixOptions.sectionMoves);
    read ("bySection", autoMixOptions.bySection);
    read ("balance", autoMixOptions.balance);
    read ("recordVoice", autoMixOptions.recordVoice);
    read ("split", autoMixSplit);
}

void DawBridge::readAutoMixMode (const juce::var& args)
{
    if (args.hasProperty ("mode"))
        autoMixOptions.mode = analysis::getModeFromKey (args["mode"].toString()); // "master" is the Master panel's flow
    if (args.hasProperty ("focus"))
        autoMixOptions.focusTrackId = (int) args["focus"];
    if (args.hasProperty ("masterLufs"))
        autoMixOptions.masterLufs = juce::jlimit (-24.0f, -6.0f, (float) args["masterLufs"]);
    if (args.hasProperty ("sectionMoves"))
        autoMixOptions.sectionMoves = (bool) args["sectionMoves"];
    if (args.hasProperty ("masterTemplate"))
    {
        const auto key = args["masterTemplate"].toString();
        autoMixOptions.masterTemplate = analysis::findMasterTemplate (key) != nullptr ? key : juce::String();
        if (const auto* found = analysis::findMasterTemplate (key))
            autoMixOptions.masterLufs = found->lufs;
    }
}

// The mastering templates for the Auto Mix panel: [{ key, name, group, lufs, ceiling, about }].
juce::var DawBridge::describeMasterTemplates()
{
    juce::Array<juce::var> list;
    for (const auto& t : analysis::getMasterTemplates())
        list.add (object ({ { "key", t.key }, { "name", t.name }, { "group", t.group }, { "lufs", t.lufs },
                            { "ceiling", t.ceiling }, { "about", t.about } }));
    return list;
}

// Every track's tag before Auto Mix listens: the one you picked (tagged), or the guess
// from its name ("" when the name says nothing, and the sound decides).
// A track's role from its name, or a MIDI track's from its instrument.
std::optional<analysis::Role> DawBridge::guessRoleFromTrack (const juce::ValueTree& track)
{
    if (const auto byName = analysis::guessRoleFromName (track[ids::name].toString()))
        return byName;
    if (! daw::Edit::isMidiTrack (track))
        return std::nullopt;
    const auto instrument = track.getChildWithName (ids::INSTRUMENT);
    return analysis::guessRoleFromInstrument (instrument[ids::plugin].toString(), instrument[ids::name].toString());
}

juce::var DawBridge::describeAutoMixTags() const
{
    juce::Array<juce::var> tracks, roles;
    for (const auto& track : edit.getTracks())
    {
        const auto tagged = track.hasProperty (ids::mixRole);
        const auto guess = guessRoleFromTrack (track);
        const auto role = tagged ? juce::String (analysis::getRoleKey (analysis::getRoleFromKey (track[ids::mixRole].toString())))
                        : guess.has_value() ? juce::String (analysis::getRoleKey (*guess)) : juce::String();
        tracks.add (object ({ { "id", (int) track[ids::id] }, { "name", track[ids::name].toString() }, { "role", role },
                              { "tagged", tagged }, { "midi", daw::Edit::isMidiTrack (track) },
                              { "priority", track[ids::mixPriority].toString().isEmpty() ? juce::String ("normal") : track[ids::mixPriority].toString() } }));
    }

    for (auto role : analysis::allRoles)
        roles.add (object ({ { "key", analysis::getRoleKey (role) }, { "name", analysis::getRoleName (role) } }));

    return object ({ { "ok", true }, { "tracks", tracks }, { "roles", roles }, { "masterTemplates", describeMasterTemplates() } });
}

// Mix by section: what changes where (MixPlan::sections), for the panel's strip.
juce::var DawBridge::describeAutoMixSections() const
{
    juce::Array<juce::var> sections;
    for (const auto& s : autoMixPlan.sections)
        sections.add (object ({ { "name", s.name }, { "start", s.start }, { "end", s.end }, { "lifted", s.lifted },
                                { "voiceDb", s.voiceDb }, { "liftDb", s.liftDb } }));
    return sections;
}

juce::var DawBridge::describeAutoMix() const
{
    const auto nameOf = [this] (int trackId)
    {
        return trackId == daw::Edit::masterId ? juce::String ("Master") : edit.getChannel (trackId)[ids::name].toString();
    };

    juce::Array<juce::var> tracks, moves, notes;
    if (autoMixSplitNote.isNotEmpty() && ! autoMixReference)
        notes.add (autoMixSplitNote);

    if (autoMixAnalysis.has_value() && ! autoMixReference)
        for (const auto& [id, profile] : autoMixAnalysis->tracks)
        {
            if (! edit.getTrack (id).isValid())
                continue;

            const auto role = autoMixRoles.count (id) > 0 ? autoMixRoles.at (id) : analysis::Role::other;
            const auto priority = edit.getTrack (id)[ids::mixPriority].toString();
            tracks.add (object ({ { "id", id }, { "name", nameOf (id) }, { "role", analysis::getRoleKey (role) },
                                  { "priority", priority.isEmpty() ? juce::String ("normal") : priority },
                                  { "lufs", profile.integratedLufs }, { "active", profile.getActiveSeconds() } }));
        }

    for (const auto& move : autoMixPlan.moves)
    {
        juce::String effect = ! move.ride.empty() ? "Volume ride" : move.values.count ("inGain") > 0 ? "Input gain"
                            : move.values.count ("pan") > 0 && ! move.insert.has_value() ? "Pan"
                            : move.values.count ("nudge") > 0 && ! move.insert.has_value() ? "Phase" : "Volume";
        if (move.sendTo != 0)
            effect = "Send to " + edit.getReturn (move.sendTo)[ids::name].toString();
        if (move.insert.has_value())
            effect = *move.insert == fx::ModuleType::paraEq     ? (move.instance > 0 ? "Parametric EQ (hum)" : "Parametric EQ")
                   : *move.insert == fx::ModuleType::gate       ? "Noise gate"
                   : *move.insert == fx::ModuleType::compressor ? "Compressor"
                   : *move.insert == fx::ModuleType::deEsser    ? "De-esser"
                   : *move.insert == fx::ModuleType::reverb     ? "Reverb"
                   : *move.insert == fx::ModuleType::saturation ? "Saturation"
                   : *move.insert == fx::ModuleType::exciter    ? "Exciter"
                   : *move.insert == fx::ModuleType::echo       ? "Echo"
                   : *move.insert == fx::ModuleType::width      ? "Stereo width"
                   : *move.insert == fx::ModuleType::transient  ? "Transient shaper"
                   : *move.insert == fx::ModuleType::dynamicEq  ? "Dynamic EQ"
                   : *move.insert == fx::ModuleType::smooth     ? "Smooth (resonances)"
                   : *move.insert == fx::ModuleType::masterEq   ? "Mastering EQ"
                   : *move.insert == fx::ModuleType::multiband  ? "Multiband compressor"
                   : *move.insert == fx::ModuleType::imager     ? "Stereo imager"
                   : *move.insert == fx::ModuleType::limiter    ? "Limiter"
                   : *move.insert == fx::ModuleType::loudness   ? "Loudness meter"
                                                                : juce::String (fx::getModuleKey (*move.insert));

        juce::Array<juce::var> reasons;
        for (const auto& reason : move.reasons)
            reasons.add (reason);

        moves.add (object ({ { "track", move.trackId }, { "name", nameOf (move.trackId) }, { "effect", effect }, { "reasons", reasons },
                             { "key", move.key }, { "group", analysis::getGroupKey (move.group) }, { "taste", move.taste },
                             { "ticked", isAutoMixTicked (move) } }));
    }

    for (const auto& note : autoMixPlan.notes)
        notes.add (note);

    auto* groups = new juce::DynamicObject();
    for (int i = 0; i < analysis::numMixGroups - 1; ++i) // the sliders (not "fixed")
        groups->setProperty (analysis::getGroupKey ((analysis::MixGroup) i), autoMixGroups[(size_t) i]);
    const juce::var groupAmounts (groups);

    const auto effects = object ({ { "eq", autoMixOptions.eq }, { "compressor", autoMixOptions.compressor },
                                   { "deEsser", autoMixOptions.deEsser }, { "reverb", autoMixOptions.reverb },
                                   { "saturation", autoMixOptions.saturation }, { "echo", autoMixOptions.echo },
                                   { "exciter", autoMixOptions.exciter }, { "width", autoMixOptions.width },
                                   { "rides", autoMixOptions.rides }, { "colour", autoMixOptions.colour }, { "sends", autoMixOptions.sends }, { "throws", autoMixOptions.throws },
                                   { "dynamicEq", autoMixOptions.dynamicEq }, { "transients", autoMixOptions.transients },
                                   { "smooth", autoMixOptions.smooth }, { "pan", autoMixOptions.pan }, { "phase", autoMixOptions.phase },
                                   { "sectionMoves", autoMixOptions.sectionMoves }, { "bySection", autoMixOptions.bySection },
                                   { "balance", autoMixOptions.balance }, { "recordVoice", autoMixOptions.recordVoice },
                                   { "normalize", autoMixOptions.normalize }, { "split", autoMixSplit } });

    return object ({ { "state", "ready" }, { "kind", autoMixReference ? "reference" : "mix" }, { "reference", autoMixReferenceName },
                     { "style", styleKey (autoMixStyle) }, { "mode", analysis::getModeKey (autoMixOptions.mode) },
                     { "focus", autoMixOptions.focusTrackId }, { "masterLufs", autoMixOptions.masterLufs },
                     { "masterTemplate", autoMixOptions.masterTemplate }, { "masterTemplates", describeMasterTemplates() }, { "effects", effects }, { "tracks", tracks }, { "moves", moves }, { "notes", notes }, { "sections", describeAutoMixSections() },
                     { "voiceOverBackingLu", autoMixPlan.voiceOverBackingLu }, { "mixLufs", autoMixPlan.mixLufs },
                     { "groups", groupAmounts }, { "amount", autoMixAmount },
                     { "applied", autoMixApplied && ! autoMixDirty }, { "after", autoMixApplied } });
}

//==============================================================================
// The "toMidi" command; args.action is one of:
//   start   { id (an audio clip), what: "melody" | "bass" | "drums", snapKey (bool, the project key),
//             quantise (0..1), grid (beats, default 0.25), sensitivity (0..1) }
//           listens in the background; "dawToMidi" brings { state: "analysing" | "done" | "cancelled" |
//           "error", ... }. Done: a new MIDI track under the clip's track, one undo step.
//   cancel
juce::var DawBridge::handleToMidi (const juce::var& args)
{
    const auto action = args["action"].toString();

    if (action == "cancel")
    {
        if (toMidiJob != nullptr)
            toMidiJob->cancel = true;
        return object ({ { "ok", true }, { "error", juce::String() } });
    }

    if (action != "start")
        return error ("Unknown Convert to MIDI action.");
    if (toMidiJob != nullptr)
        return error ("Already converting a clip to MIDI.");

    const auto clip = edit.getClip (arg (args, "id", -1));
    if (! clip.isValid() || daw::Edit::isMidiClip (clip))
        return error ("Pick an audio clip to convert to MIDI.");

    const auto what = args["what"].toString();
    if (what != "melody" && what != "bass" && what != "drums")
        return error ("Pick melody, bass or drums.");

    auto source = engine.getAudioPool().loadNow (juce::File (clip[ids::file].toString()));
    if (source == nullptr)
        return error ("The clip's audio couldn't be read.");

    const auto settings = daw::Edit::getWarpSettings (clip);
    const auto rate = engine.getAudioPool().getSampleRate();
    const auto tempo = edit.getTempoMap();

    auto job = std::make_shared<ToMidiJob>();
    job->kind = what;
    job->clipId = (int) clip[ids::id];
    job->trackId = (int) clip.getParent()[ids::id];
    job->clipStart = (double) clip[ids::start];
    job->clipOffset = (double) clip[ids::offset];
    job->clipLength = (double) clip[ids::length];
    job->map = settings.map;
    job->name = clip[ids::name].toString();
    job->transpose = what == "drums" ? 0 : (int) std::round (settings.semitones);

    // File time of the analysed stretch, and the grid moved into it.
    const auto fileFrom = juce::jmax (0.0, settings.map.toSource (job->clipOffset));
    const auto fileTo = settings.map.toSource (job->clipOffset + job->clipLength);
    const auto quantise = juce::jlimit (0.0f, 1.0f, (float) (double) args.getProperty ("quantise", 0.0));
    const auto steps = juce::jlimit (0.0625, 4.0, args.hasProperty ("grid") ? (double) args["grid"] : 0.25);
    const auto sensitivity = juce::jlimit (0.0f, 1.0f, (float) (double) args.getProperty ("sensitivity", 0.5));
    const auto key = (bool) args.getProperty ("snapKey", false) ? edit.getKey() : -1;
    const auto minor = edit.isKeyMinor();

    // The tempo map's lines are timeline seconds: into the clip's content, then the file.
    std::vector<double> grid;
    if (quantise > 0.0f)
        for (const auto line : tempo.makeGrid (steps, job->clipStart, job->clipStart + job->clipLength))
        {
            const auto t = settings.map.toSource (line - job->clipStart + job->clipOffset);
            if (t >= fileFrom - 0.2 && t <= fileTo + 0.2)
                grid.push_back (t);
        }
    std::sort (grid.begin(), grid.end());

    job->origin = what == "drums" ? fileFrom : 0.0;
    toMidiJob = job;

    juce::Thread::launch ([job, source, rate, what, fileFrom, fileTo, quantise, sensitivity, key, minor, grid]
    {
        namespace tomidi = analysis::tomidi;
        const auto keepGoing = [job] { return ! job->cancel.load(); };

        if (what == "drums")
        {
            const auto first = juce::jlimit (0, source->getNumSamples(), (int) std::floor (fileFrom * rate));
            const auto last = juce::jlimit (first, source->getNumSamples(), (int) std::ceil (fileTo * rate));
            juce::AudioBuffer<float> part (source->getNumChannels(), last - first);
            for (int ch = 0; ch < part.getNumChannels(); ++ch)
                part.copyFrom (ch, 0, *source, ch, first, last - first);

            tomidi::DrumOptions options;
            options.sensitivity = sensitivity;
            options.quantise = quantise;
            for (const auto t : grid)
                options.grid.push_back (t - fileFrom);
            job->notes = tomidi::drumsToMidi (part, rate, options, keepGoing);
        }
        else
        {
            auto options = what == "bass" ? tomidi::MelodyOptions::bass() : tomidi::MelodyOptions();
            options.key = key;
            options.minor = minor;
            options.sensitivity = sensitivity;
            options.quantise = quantise;
            options.grid = grid;
            const auto track = analysis::pitch::analyseCached (*source, rate);
            if (keepGoing())
                job->notes = tomidi::melodyToMidi (*track, options, fileFrom, fileTo);
        }
        job->finished = true;
    });

    emit ("dawToMidi", object ({ { "state", "analysing" }, { "clip", job->clipId } }));
    return object ({ { "ok", true }, { "error", juce::String() } });
}

//==============================================================================
// The "backingVocals" command; args.action is one of:
//   start   { id (an audio clip with a sung lead), parts: up to 4 of analysis::harmony::getPartKeys(),
//             feel: "tight" | "loose", follow: "chords" (the other tracks' chords, default) | "key" }
//             separate: true = one audio track per voice, else one track with all the voices
//           listens in the background; "dawBackingVocals" brings { state: "analysing" (progress,
//           stage "rendering" once the voices are being printed) | "done" | "cancelled" | "error", ... }.
//           Done: plain audio tracks under the lead's (clips of rendered audio, a normal mixer strip),
//           one undo step.
//   cancel
juce::var DawBridge::handleBackingVocals (const juce::var& args)
{
    namespace harmony = analysis::harmony;
    const auto action = args["action"].toString();

    if (action == "cancel")
    {
        if (backingJob != nullptr)
            backingJob->cancel = true;
        return object ({ { "ok", true }, { "error", juce::String() } });
    }

    if (action != "start")
        return error ("Unknown backing vocals action.");
    if (backingJob != nullptr || backingRender != nullptr)
        return error ("Already building backing vocals.");

    const auto clip = edit.getClip (arg (args, "id", -1));
    if (! clip.isValid() || daw::Edit::isMidiClip (clip))
        return error ("Pick an audio clip with a sung lead.");
    if (! daw::Edit::getLinkedClips (clip).isEmpty())
        return error ("The clip is on a linked track: unlink it first.");

    auto job = std::make_shared<BackingJob>();
    const auto keys = harmony::getPartKeys();
    if (const auto* list = args["parts"].getArray())
        for (const auto& part : *list)
            if (keys.contains (part.toString()) && job->parts.size() < 4)
                job->parts.push_back (harmony::partFromKey (part.toString()));
    if (job->parts.empty())
        return error ("Pick at least one voice.");
    job->separate = arg (args, "separate", false);
    job->feel = args["feel"].toString() == "loose" ? harmony::Feel::loose : harmony::Feel::tight;

    auto source = engine.getAudioPool().loadNow (juce::File (clip[ids::file].toString()));
    if (source == nullptr)
        return error ("The clip's audio couldn't be read.");

    job->clipId = (int) clip[ids::id];
    job->trackId = (int) clip.getParent()[ids::id];
    const auto rate = engine.getAudioPool().getSampleRate();
    const auto clipStart = (double) clip[ids::start], clipOffset = (double) clip[ids::offset], clipLength = (double) clip[ids::length];
    const auto map = daw::Edit::getEffectiveWarp (clip);

    // The chords: the song without its voices, over the clip's stretch of the timeline.
    std::shared_ptr<daw::Exporter> exporter;
    if (args.getProperty ("follow", "chords").toString() != "key")
    {
        daw::Edit backing;
        backing.replaceState (edit.getState().createCopy());
        auto playing = 0;
        for (const auto& track : backing.getTracks())
        {
            const auto role = track[ids::mixRole].toString();
            const auto voice = (int) track[ids::id] == job->trackId || role == analysis::getRoleKey (analysis::Role::voice)
                            || role == analysis::getRoleKey (analysis::Role::backingVocal);
            if (voice)
                backing.setTrackMute ((int) track[ids::id], true);
            else if (! (bool) track[ids::mute])
                for (const auto& other : track)
                    if (other.hasType (ids::CLIP) && (double) other[ids::start] < clipStart + clipLength
                        && (double) other[ids::start] + (double) other[ids::length] > clipStart)
                        ++playing;
            backing.setTrackSolo ((int) track[ids::id], false);
        }

        if (playing > 0)
        {
            engine.captureInstrumentStates(); // the render loads its own instruments from these
            daw::Exporter::Settings settings;
            settings.sampleRate = rate;
            settings.bitDepth = 32;
            settings.start = clipStart;
            settings.end = clipStart + clipLength;
            settings.tail = 0.0;
            exporter = std::make_shared<daw::Exporter> (backing, settings); // snapshot on this thread
        }
    }

    backingJob = job;
    juce::Thread::launch ([job, source, rate, exporter, clipOffset, map]
    {
        if (exporter != nullptr)
        {
            const auto file = juce::File::createTempFile (".wav");
            const auto result = exporter->exportMix (file, [job] (double p) { job->progress = 0.7 * p; return ! job->cancel.load(); });
            if (result.error.isEmpty() && ! result.cancelled && ! job->cancel)
            {
                juce::AudioFormatManager formats;
                formats.registerBasicFormats();
                if (std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file)); reader != nullptr)
                {
                    juce::AudioBuffer<float> audio ((int) reader->numChannels, (int) reader->lengthInSamples);
                    reader->read (&audio, 0, audio.getNumSamples(), 0, true, true);
                    const auto keepGoing = [job] { return ! job->cancel.load(); };
                    job->key = analysis::detectKey (audio, rate, keepGoing);
                    for (const auto& segment : analysis::detectChords (audio, rate, job->key.isValid() ? &job->key : nullptr, keepGoing))
                        job->chords.push_back ({ map.toSource (segment.start / rate + clipOffset), segment.chord });
                    job->listened = true;
                }
            }
            file.deleteFile();
        }
        job->progress = 0.75;
        if (! job->cancel)
            job->track = analysis::pitch::analyseCached (*source, rate);
        job->progress = 1.0;
        job->finished = true;
    });

    emit ("dawBackingVocals", object ({ { "state", "analysing" }, { "clip", job->clipId }, { "progress", 0.0 } }));
    return object ({ { "ok", true }, { "error", juce::String() } });
}

void DawBridge::finishBackingVocals()
{
    namespace harmony = analysis::harmony;
    auto job = std::move (backingJob);
    if (job->cancel)
    {
        emit ("dawBackingVocals", object ({ { "state", "cancelled" } }));
        return;
    }

    const auto lead = edit.getTrack (job->trackId);
    const auto clip = edit.getClip (job->clipId);
    if (! lead.isValid() || ! clip.isValid() || job->track == nullptr)
    {
        emit ("dawBackingVocals", object ({ { "state", "error" }, { "error", "The clip was removed while it was listened to." } }));
        return;
    }

    const auto notes = daw::backing::getLeadNotes (clip, *job->track);
    if (notes.size() < 2)
    {
        emit ("dawBackingVocals", object ({ { "state", "error" }, { "error", "No sung notes were found in the clip. It needs a single voice, without the band." } }));
        return;
    }

    harmony::Context context;
    context.tonic = edit.getKey();
    context.minor = edit.isKeyMinor();
    if (context.tonic < 0 && job->key.isValid())
        context.tonic = job->key.key, context.minor = job->key.minor;
    context.chords = job->chords;
    context.transpose = (float) daw::Edit::getWarpSettings (clip).semitones;
    if (context.tonic < 0)
    {
        const auto guess = harmony::guessKey (notes);
        context.tonic = guess.key;
        context.minor = guess.minor;
    }

    // The voices are built on a scratch copy of the session and printed to audio there, so
    // the real session only gets plain tracks and clips.
    const auto leadVolume = (float) lead.getProperty (ids::volume, 0.0f);
    const auto count = (int) job->parts.size();
    auto render = std::make_shared<BackingRender>();
    render->trackId = job->trackId;
    render->separate = job->separate;
    render->clipStart = (double) clip[ids::start];
    const auto clipLength = (double) clip[ids::length];
    render->chords = (int) job->chords.size();
    render->listened = job->listened;
    render->key = context.tonic >= 0 ? analysis::KeyEstimate::getName (context.tonic, context.minor) : juce::String();

    auto scratch = std::make_shared<daw::Edit>();
    scratch->replaceState (edit.getState().createCopy());
    std::vector<int> scratchTracks;
    for (int i = 0; i < count; ++i)
    {
        const auto part = job->parts[(size_t) i];
        const auto voice = harmony::makeVoice (notes, part, context, job->feel, i);
        const auto trackId = (int) scratch->addTrack ("voice", scratch->getTracks().size())[ids::id];
        // In pairs, left and right, the second pair wider; an odd one out in the middle.
        const auto pair = i / 2;
        const auto alone = i == count - 1 && count % 2 == 1;
        render->pans.push_back (alone ? 0.0f : (i % 2 == 0 ? -1.0f : 1.0f) * (pair == 0 ? 0.35f : 0.7f));
        render->volumes.push_back (juce::jlimit (-60.0f, 6.0f, leadVolume + voice.levelDb));
        render->partNames.push_back (harmony::getPartName (part));
        daw::backing::addVoiceClip (*scratch, job->clipId, trackId, voice);
        scratchTracks.push_back (trackId);
    }
    for (const auto& track : scratch->getTracks())
        if (std::find (scratchTracks.begin(), scratchTracks.end(), (int) track[ids::id]) == scratchTracks.end())
            scratch->setTrackMute ((int) track[ids::id], true);

    engine.captureInstrumentStates();
    daw::Exporter::Settings settings;
    settings.sampleRate = engine.getAudioPool().getSampleRate();
    settings.bitDepth = 32;
    settings.start = render->clipStart;
    settings.end = render->clipStart + clipLength;
    settings.tail = 0.0;
    auto exporter = std::make_shared<daw::Exporter> (*scratch, settings); // snapshot on this thread

    const auto folder = getRecordingFolder();
    const auto base = lead[ids::name].toString() + " backing";
    juce::Array<juce::File> voiceFiles;
    for (int i = 0; i < count; ++i)
        voiceFiles.add (folder.getNonexistentChildFile (juce::File::createLegalFileName (base + " " + render->partNames[(size_t) i]), ".wav", false));

    backingRender = render;
    juce::Thread::launch ([render, exporter, scratch, voiceFiles, scratchTracks, base, folder]
    {
        const auto count = (int) scratchTracks.size();
        for (int i = 0; i < count && render->error.isEmpty() && ! render->cancel; ++i)
        {
            const auto result = exporter->exportTrack (scratchTracks[(size_t) i], voiceFiles[i],
                                                       [&] (double p) { render->progress = (i + p) / (count + (render->separate ? 0 : 0.2)); return ! render->cancel.load(); });
            if (result.error.isNotEmpty())
                render->error = result.error;
        }

        if (render->error.isEmpty() && ! render->cancel)
        {
            if (render->separate)
            {
                render->files = voiceFiles;
                for (int i = 0; i < count; ++i)
                    render->names.add (base + " " + render->partNames[(size_t) i]);
            }
            else
            {
                // All the voices into one stereo file, each at its own level and pan.
                juce::AudioFormatManager formats;
                formats.registerBasicFormats();
                juce::AudioBuffer<float> sum;
                double rate = 44100.0;
                for (int i = 0; i < count; ++i)
                {
                    std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (voiceFiles[i]));
                    if (reader == nullptr)
                        continue;
                    rate = reader->sampleRate;
                    juce::AudioBuffer<float> audio (2, (int) reader->lengthInSamples);
                    reader->read (&audio, 0, audio.getNumSamples(), 0, true, true);
                    if (sum.getNumSamples() < audio.getNumSamples())
                        sum.setSize (2, audio.getNumSamples(), true, true, false);
                    const auto gain = juce::Decibels::decibelsToGain (render->volumes[(size_t) i]);
                    const auto pan = render->pans[(size_t) i];
                    sum.addFrom (0, 0, audio, 0, 0, audio.getNumSamples(), gain * juce::jmin (1.0f, 1.0f - pan));
                    sum.addFrom (1, 0, audio, 1, 0, audio.getNumSamples(), gain * juce::jmin (1.0f, 1.0f + pan));
                }
                const auto file = folder.getNonexistentChildFile (juce::File::createLegalFileName (base + " vocals"), ".wav", false);
                if (sum.getNumSamples() > 0)
                {
                    juce::WavAudioFormat wav;
                    std::unique_ptr<juce::FileOutputStream> stream (file.createOutputStream());
                    if (stream != nullptr)
                        if (std::unique_ptr<juce::AudioFormatWriter> writer (wav.createWriterFor (stream.get(), rate, 2, 32, {}, 0)); writer != nullptr)
                        {
                            stream.release();
                            writer->writeFromAudioSampleBuffer (sum, 0, sum.getNumSamples());
                        }
                }
                if (file.existsAsFile())
                {
                    render->files.add (file);
                    render->names.add (base + " vocals");
                }
                else
                {
                    render->error = "The backing vocals couldn't be written.";
                }
                for (const auto& f : voiceFiles)
                    f.deleteFile();
            }
        }
        else if (render->cancel)
        {
            for (const auto& f : voiceFiles)
                f.deleteFile();
        }
        render->progress = 1.0;
        render->finished = true;
    });

    emit ("dawBackingVocals", object ({ { "state", "analysing" }, { "stage", "rendering" }, { "progress", 0.0 } }));
}

void DawBridge::finishBackingRender()
{
    auto render = std::move (backingRender);
    if (render->cancel)
    {
        emit ("dawBackingVocals", object ({ { "state", "cancelled" } }));
        return;
    }
    if (render->error.isNotEmpty() || render->files.isEmpty())
    {
        emit ("dawBackingVocals", object ({ { "state", "error" }, { "error", render->error.isNotEmpty() ? render->error : juce::String ("The voices couldn't be rendered.") } }));
        return;
    }

    const auto lead = edit.getTrack (render->trackId);
    if (! lead.isValid())
    {
        emit ("dawBackingVocals", object ({ { "state", "error" }, { "error", "The lead track was removed while the voices were rendered." } }));
        return;
    }

    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    edit.getUndoManager().beginNewTransaction ("Build backing vocals");
    const auto leadVolume = (float) lead.getProperty (ids::volume, 0.0f);
    auto index = edit.getTracks().indexOf (lead) + 1;
    juce::Array<juce::var> names;
    for (int i = 0; i < render->files.size(); ++i)
    {
        std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (render->files[i]));
        if (reader == nullptr || reader->lengthInSamples <= 0)
            continue;
        const auto seconds = (double) reader->lengthInSamples / reader->sampleRate;
        reader.reset();

        const auto trackId = (int) edit.addTrack (render->names[i].substring (0, 60), index++)[ids::id];
        // Kept so Auto Mix and the chord listening know these are not the lead.
        edit.getTrack (trackId).setProperty (ids::mixRole, analysis::getRoleKey (analysis::Role::backingVocal), &edit.getUndoManager());
        if (lead.hasProperty (ids::colour))
            edit.getTrack (trackId).setProperty (ids::colour, lead[ids::colour], &edit.getUndoManager());
        if (render->separate)
        {
            edit.setTrackVolume (trackId, render->volumes[(size_t) i]);
            edit.setTrackPan (trackId, render->pans[(size_t) i]);
        }
        else
        {
            edit.setTrackVolume (trackId, leadVolume);
        }
        edit.addClip (trackId, render->files[i], render->clipStart, seconds);
        // Where the lead goes: the same reverb and echo sends.
        for (const auto& send : lead)
            if (send.hasType (ids::SEND))
                edit.setSend (trackId, (int) send[ids::target], (float) send[ids::level]);
        names.add (render->separate ? render->partNames[(size_t) i] : juce::String ("Backing vocals"));
    }
    edit.getUndoManager().beginNewTransaction();
    sessionChanged = true;

    emit ("dawBackingVocals", object ({ { "state", "done" }, { "count", (int) render->partNames.size() }, { "tracks", names.size() }, { "parts", names },
                                        { "chords", render->chords }, { "listened", render->listened }, { "key", render->key } }));
}

void DawBridge::finishToMidi()
{
    auto job = std::move (toMidiJob);
    if (job->cancel)
    {
        emit ("dawToMidi", object ({ { "state", "cancelled" } }));
        return;
    }

    const auto source = edit.getTrack (job->trackId);
    const auto clip = edit.getClip (job->clipId);
    if (! source.isValid() || ! clip.isValid())
    {
        emit ("dawToMidi", object ({ { "state", "error" }, { "error", "The clip was removed while it was listened to." } }));
        return;
    }

    // Onto the timeline, and out of the clip's range.
    struct Placed { double time, length; int pitch, velocity; };
    std::vector<Placed> placed;
    const auto end = job->clipStart + job->clipLength;
    for (const auto& n : job->notes)
    {
        const auto fileStart = n.time + job->origin;
        const auto start = job->clipStart + job->map.toTarget (fileStart) - job->clipOffset;
        const auto stop = job->clipStart + job->map.toTarget (fileStart + n.length) - job->clipOffset;
        if (start < job->clipStart - 1.0e-6 || start >= end)
            continue;
        const auto pitch = juce::jlimit (0, 127, n.pitch + job->transpose);
        placed.push_back ({ start, juce::jmax (0.02, juce::jmin (stop, end) - start), pitch, n.velocity });
    }

    if (placed.empty())
    {
        emit ("dawToMidi", object ({ { "state", "done" }, { "count", 0 },
                                     { "note", job->kind == "drums" ? "No drum hits were found. On a full song, split it into stems first and convert the drums."
                                                                    : "No notes were found. Try a higher sensitivity, or a clip with a clear single line." } }));
        return;
    }

    const auto instrumentId = job->kind == "drums" ? "builtin:beat" : job->kind == "bass" ? "builtin:bass" : "builtin:grand";
    const auto info = processor.getPluginHost().findInstrument (instrumentId);
    if (! info.has_value())
    {
        emit ("dawToMidi", object ({ { "state", "error" }, { "error", "The instrument for this part isn't available." } }));
        return;
    }

    const auto label = juce::String (job->kind == "drums" ? "Drums" : job->kind == "bass" ? "Bass" : "Melody");
    edit.getUndoManager().beginNewTransaction ("Convert to MIDI");
    auto track = edit.addMidiTrack ((job->name + " " + label + " MIDI").substring (0, 60), *info,
                                    edit.getTracks().indexOf (source) + 1);
    const auto trackId = (int) track[ids::id];
    const auto midiClip = edit.addMidiClip (trackId, job->clipStart, job->clipLength, job->name + " " + label.toLowerCase());
    if (! midiClip.isValid())
    {
        emit ("dawToMidi", object ({ { "state", "error" }, { "error", "Couldn't add the MIDI clip." } }));
        return;
    }

    const auto midiClipId = (int) midiClip[ids::id];
    for (const auto& n : placed)
        edit.addNote (midiClipId, n.pitch, n.time - job->clipStart, n.length, n.velocity);

    sessionChanged = true;
    emit ("dawToMidi", object ({ { "state", "done" }, { "count", (int) placed.size() }, { "track", trackId },
                                 { "clip", midiClipId }, { "kind", job->kind } }));
}

//==============================================================================
// Mix Check: the context the checks and the fixes need, read from the session as it is now
// (so a fix after you moved a fader starts from where the fader is).
analysis::CheckContext DawBridge::buildMixCheckContext() const
{
    analysis::CheckContext context;
    context.style = mixCheckStyle;
    context.targetLufs = mixCheckTarget;
    context.roles = mixCheckRoles;
    context.masterVolume = (float) edit.getMaster().getProperty (ids::volume, 0.0f);

    const auto readInserts = [&] (const juce::ValueTree& owner, int id)
    {
        for (const auto& insert : daw::Edit::getInserts (owner))
            for (int type = 0; type < fx::numModuleTypes; ++type)
                if (insert[ids::type].toString() == fx::getModuleKey ((fx::ModuleType) type))
                {
                    context.inserts[id].push_back ((fx::ModuleType) type);
                    if (id == daw::Edit::masterId)
                        for (int i = 0; i < insert.getNumProperties(); ++i)
                        {
                            const auto name = insert.getPropertyName (i);
                            if (const auto value = insert.getProperty (name); ! value.isVoid() && ! value.isObject() && ! value.isArray())
                                context.masterValues[name.toString()] = (float) value; // loaded projects hold numbers as text
                        }
                }
    };

    for (const auto& track : edit.getTracks())
    {
        const auto id = (int) track[ids::id];
        context.names[id] = track[ids::name].toString();
        context.volumes[id] = (float) track.getProperty (ids::volume, 0.0f);
        if ((bool) track.getProperty (ids::mute, false))
            context.muted.insert (id);
        readInserts (track, id);

        // Narrow cuts on the mains and its harmonics: Mix Check measures the sources, so it
        // wouldn't hear them.
        for (const auto& insert : daw::Edit::getInserts (track))
            if (insert[ids::type].toString() == fx::getModuleKey (fx::ModuleType::paraEq))
                for (int bell = 1; bell <= 3; ++bell)
                {
                    const auto prefix = "peqBell" + juce::String (bell);
                    const auto hz = (float) insert.getProperty (juce::Identifier (prefix + "Freq"), 0.0f);
                    const auto gain = (float) insert.getProperty (juce::Identifier (prefix + "Gain"), 0.0f);
                    for (const auto mains : { 50.0f, 60.0f })
                        for (int harmonic = 1; harmonic <= 4; ++harmonic)
                            if (gain <= -4.0f && std::abs (hz - mains * (float) harmonic) <= 0.02f * mains * (float) harmonic)
                                context.humCut.insert (id);
                }
    }
    readInserts (edit.getMaster(), daw::Edit::masterId);
    return context;
}

juce::var DawBridge::describeMixCheck() const
{
    const auto context = buildMixCheckContext();
    juce::Array<juce::var> findings;
    int index = 0;
    for (const auto& f : mixCheckReport.findings)
    {
        const auto nameOf = [&context] (int id) { const auto it = context.names.find (id); return it != context.names.end() ? it->second : juce::String(); };
        const auto fixLabel = f.fix == analysis::FixKind::master     ? "Master it"
                            : f.fix == analysis::FixKind::tonal      ? "Even out the balance"
                            : f.fix == analysis::FixKind::monoLows   ? "Mono the lows"
                            : f.fix == analysis::FixKind::narrow     ? "Narrow it a little"
                            : f.fix == analysis::FixKind::masking    ? "Make room"
                            : f.fix == analysis::FixKind::clipping   ? "Trim the input"
                            : f.fix == analysis::FixKind::hum        ? "Cut the hum"
                            : f.fix == analysis::FixKind::deEss      ? "De-ess"
                            : f.fix == analysis::FixKind::voiceLevel ? "Set the level"
                                                                     : "";
        findings.add (object ({ { "index", index }, { "key", f.key }, { "severity", f.severity }, { "track", f.trackId }, { "trackName", nameOf (f.trackId) },
                                { "other", f.otherTrackId }, { "from", f.from }, { "to", f.to }, { "value", f.value }, { "target", f.target },
                                { "fix", analysis::getFixKey (f.fix) }, { "fixLabel", fixLabel }, { "fixed", mixCheckFixed.count (index) > 0 },
                                { "title", f.title }, { "detail", f.detail }, { "why", f.why } }));
        ++index;
    }

    return object ({ { "state", "ready" }, { "style", styleKey (mixCheckStyle) }, { "target", mixCheckTarget }, { "score", mixCheckReport.score },
                     { "empty", mixCheckReport.empty }, { "lufs", mixCheckReport.lufs }, { "truePeak", mixCheckReport.truePeakDb },
                     { "range", mixCheckReport.loudnessRange }, { "plr", mixCheckReport.plr }, { "seconds", mixCheckReport.seconds },
                     { "tracks", mixCheckReport.tracksChecked }, { "findings", findings } });
}

// The "mixCheck" command; args.action is one of:
//   run {style, target}  measure every track and the mix (background); "dawMixCheck" brings the
//                        report. target: -14 streaming, -16 dynamic, -10 loud (LUFS)
//   fix {index}          apply the fix of finding `index` as one undo step ("Mix Check")
//                        -> { ok, notes, moves }; the finding stays listed (run again to confirm)
//   text                 the report as plain text -> { ok, text }
//   copy                 put that text on the clipboard
//   get                  the last report (describeMixCheck), or { ok: false } before the first run
//   cancel
juce::var DawBridge::handleMixCheck (const juce::var& args, Complete& complete)
{
    const auto action = args["action"].toString();

    if (action == "cancel")
    {
        if (mixCheckJob != nullptr)
            mixCheckJob->cancel = true;
        return error ({});
    }

    if (action == "get")
        return mixCheckTracks.has_value() ? describeMixCheck() : error ("Nothing checked yet.");

    if (action == "text" || action == "copy")
    {
        if (! mixCheckTracks.has_value())
            return error ("Nothing checked yet.");
        const auto context = buildMixCheckContext();
        const auto text = analysis::reportToText (mixCheckReport, context.names);
        if (action == "copy")
        {
            juce::SystemClipboard::copyTextToClipboard (text);
            return error ({});
        }
        return object ({ { "ok", true }, { "text", text } });
    }

    if (action == "save")
    {
        if (! mixCheckTracks.has_value())
            return error ("Nothing checked yet.");
        const auto context = buildMixCheckContext();
        const auto text = analysis::reportToText (mixCheckReport, context.names);
        withChooser ("Save the Mix Check report", juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("Mix Check.txt"), "*.txt",
                     juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles | juce::FileBrowserComponent::warnAboutOverwriting,
                     [text] (const juce::File& file)
                     {
                         const auto target = file.withFileExtension ("txt");
                         return target.replaceWithText (text) ? object ({ { "ok", true }, { "path", target.getFullPathName() } })
                                                              : error ("Couldn't write " + target.getFileName() + ".");
                     },
                     complete);
        return {};
    }

    if (action == "fix")
    {
        if (! mixCheckTracks.has_value())
            return error ("Check the mix first.");
        const auto index = (int) args["index"];
        if (index < 0 || index >= (int) mixCheckReport.findings.size())
            return error ("That finding is gone: check the mix again.");

        const auto& finding = mixCheckReport.findings[(size_t) index];
        if (finding.trackId != 0 && ! edit.getTrack (finding.trackId).isValid())
            return error ("That track is gone: check the mix again.");

        const auto plan = analysis::planFix (finding, *mixCheckTracks, mixCheckMix, buildMixCheckContext());
        if (plan.moves.empty())
            return error (plan.notes.isEmpty() ? juce::String ("Nothing to change for this one.") : plan.notes[0]);

        analysis::applyMix (edit, plan, 1.0f, mixCheckUndoName);
        // Loudness and true peak share one fix: both are done.
        juce::Array<juce::var> fixedIndexes;
        for (int i = 0; i < (int) mixCheckReport.findings.size(); ++i)
            if (i == index || (finding.fix == analysis::FixKind::master && mixCheckReport.findings[(size_t) i].fix == analysis::FixKind::master))
            {
                mixCheckFixed.insert (i);
                fixedIndexes.add (i);
            }

        juce::Array<juce::var> reasons;
        for (const auto& move : plan.moves)
            for (const auto& reason : move.reasons)
                reasons.add (reason);
        for (const auto& note : plan.notes)
            reasons.add (note);
        emit ("dawMixCheck", object ({ { "state", "fixed" }, { "index", index }, { "reasons", reasons } }));
        return object ({ { "ok", true }, { "reasons", reasons }, { "fixed", fixedIndexes } });
    }

    if (action == "run")
    {
        if (mixCheckJob != nullptr)
            return error ("Mix Check is already listening.");
        if (edit.getTracks().isEmpty() || engine.getLength() <= 0)
            return error ("Record or import something first.");

        if (args.hasProperty ("style"))
            mixCheckStyle = styleFromKey (args["style"].toString());
        if (args.hasProperty ("target"))
            mixCheckTarget = juce::jlimit (-24.0f, -6.0f, (float) args["target"]);

        engine.captureInstrumentStates();
        auto job = std::make_shared<MixCheckJob>();
        // Snapshots on this thread: the tracks as their sources play (shared with Auto Mix through
        // the cache) and the mix as it plays now, through the master.
        auto tracks = std::make_shared<analysis::SessionAnalyser> (edit, analysis::SessionAnalyser::Point::source, false, engine.getSampleRate());
        auto mix = std::make_shared<analysis::SessionAnalyser> (edit, analysis::SessionAnalyser::Point::stem, true, engine.getSampleRate(), false);
        mixCheckJob = job;

        juce::Thread::launch ([tracks, mix, job, cache = profileCache]
        {
            job->tracks = tracks->run ([job] (double p) { job->progress = 0.7 * p; return ! job->cancel.load(); }, cache.get());
            job->cancelled = job->tracks.cancelled;
            if (! job->cancelled)
            {
                auto result = mix->run ([job] (double p) { job->progress = 0.7 + 0.3 * p; return ! job->cancel.load(); }, cache.get());
                job->cancelled = result.cancelled;
                if (result.mix.has_value())
                    job->mix = std::move (*result.mix);
            }
            job->finished = true;
        });
        return error ({});
    }

    return error ("Unknown Mix Check action.");
}

//==============================================================================
// The "key" command; args.action is one of:
//   detect      listen to every track (background); "dawKey" brings the result, which
//               also becomes the session's key (one undo step)
//   cancel
//   get         the last result (describeKey)
//   set {key, minor}   pick the key by hand (key -1 forgets it)
//   autotune    set every autotune insert in the session to the key -> { ok, count }
juce::var DawBridge::handleKey (const juce::var& args)
{
    const auto action = args["action"].toString();

    if (action == "detect")
    {
        if (keyJob != nullptr)
            return error ("Already listening for the key.");
        if (edit.getTracks().isEmpty())
            return error ("Add a track with some music first.");

        engine.captureInstrumentStates(); // the analysis loads its own instruments from these
        auto job = std::make_shared<KeyJob>();
        auto analyser = std::make_shared<analysis::SessionAnalyser> (edit, analysis::SessionAnalyser::Point::source, false,
                                                                     engine.getSampleRate());
        keyJob = job;

        juce::Thread::launch ([analyser, job, cache = profileCache]
        {
            job->result = analyser->run ([job] (double p) { job->progress = p; return ! job->cancel.load(); }, cache.get());
            job->finished = true;
        });

        emit ("dawKey", object ({ { "state", "analysing" }, { "progress", 0.0 } }));
        return error ({});
    }

    if (action == "cancel")
    {
        if (keyJob != nullptr)
            keyJob->cancel = true;
        return error ({});
    }

    if (action == "get")
        return describeKey();

    if (action == "set")
    {
        edit.setKey (arg (args, "key", -1), arg (args, "minor", false));
        return error ({});
    }

    if (action == "autotune")
    {
        if (edit.getKey() < 0)
            return error ("Detect or pick the song's key first.");

        auto result = error ({});
        result.getDynamicObject()->setProperty ("count", setAutotunesToKey());
        return result;
    }

    return error ("Unknown key action: " + action);
}

//==============================================================================
// "songMap" { action, ... }: the song's sections, bars and tempo (analysis::structure).
//   detect  { clip? }   listen to the whole mix, or to one audio clip (an imported song),
//                       in the background; "dawSongMap" brings the result
//   cancel
//   get                 the last result (describeSongMap)
//   apply   { markers, follow }  as one undo step: the sections become ruler sections
//                       (replacing the ones there are), and/or "Follow the performance":
//                       the tempo map follows the played beats, bar lines on the downbeats
//                       -> { ok, sections, leadInBars }
//   clear               remove the section markers
juce::var DawBridge::handleSongMap (const juce::var& args)
{
    const auto action = args["action"].toString();

    if (action == "detect")
    {
        if (songMapJob != nullptr)
            return error ("Already listening to the song.");

        auto job = std::make_shared<SongMapJob>();
        const auto beatsPerBar = edit.getBeatsPerBar();
        const auto clipId = arg (args, "clip", -1);

        if (clipId >= 0)
        {
            const auto clip = edit.getClip (clipId);
            if (! clip.isValid() || daw::Edit::isMidiClip (clip))
                return error ("Pick an audio clip (a song or a recording) to map.");

            const juce::File file (clip[ids::file].toString());
            const auto warpSettings = daw::Edit::getWarpSettings (clip);
            auto audio = engine.getAudioPool().get (file, warpSettings);
            if (audio == nullptr) // not decoded yet (nothing has played it): decode it now
                audio = engine.getAudioPool().loadNow (file, warpSettings);
            if (audio == nullptr)
                return error ("The clip's audio can't be read.");

            const auto rate = engine.getAudioPool().getSampleRate();
            const auto offset = juce::jmax ((juce::int64) 0, (juce::int64) std::llround ((double) clip[ids::offset] * rate));
            const auto length = juce::jmin ((juce::int64) audio->getNumSamples() - offset,
                                            (juce::int64) std::llround ((double) clip[ids::length] * rate));
            if (length < (juce::int64) (rate * 4.0))
                return error ("The clip is too short to map: it needs a few bars of music.");

            job->clip = clipId;
            job->offset = (double) clip[ids::start];
            songMapJob = job;

            juce::Thread::launch ([job, audio, rate, offset, length, beatsPerBar]
            {
                juce::AudioBuffer<float> region (audio->getNumChannels(), (int) length);
                for (int ch = 0; ch < region.getNumChannels(); ++ch)
                    region.copyFrom (ch, 0, *audio, ch, (int) offset, (int) length);
                job->progress = 0.2;

                analysis::structure::Options options;
                options.beatsPerBar = beatsPerBar;
                job->map = analysis::structure::analyse (region, rate, options, [job] { return ! job->cancel.load(); });
                job->finished = true;
            });
        }
        else
        {
            // The whole song as it sounds: the session rendered offline (like an export).
            double songSeconds = 0.0;
            for (const auto& track : edit.getTracks())
                for (const auto& clip : track)
                    if (clip.hasType (ids::CLIP))
                        songSeconds = juce::jmax (songSeconds, (double) clip[ids::start] + (double) clip[ids::length]);
            songSeconds = juce::jmax (songSeconds, daw::patterns::getBlocksEnd (edit.getState(), edit.getTempoMap()));
            if (songSeconds < 4.0)
                return error ("Add a few bars of music first (or pick a clip to map).");

            engine.captureInstrumentStates();
            const auto snapshot = edit.getState().createCopy();
            const auto rate = 48000.0;
            songMapJob = job;

            juce::Thread::launch ([job, snapshot, rate, songSeconds, beatsPerBar]
            {
                constexpr int blockSize = 4096;
                const auto total = (juce::int64) std::llround (songSeconds * rate);
                juce::AudioBuffer<float> mix (1, (int) total);
                {
                    daw::Edit copy;
                    copy.replaceState (snapshot);
                    daw::DawEngine offline (copy, false);
                    offline.prepare (rate, blockSize);
                    offline.loadAllNow();
                    offline.seek (0);
                    offline.play();

                    juce::AudioBuffer<float> buffer (2, blockSize);
                    for (juce::int64 done = 0; done < total && ! job->cancel; done += blockSize)
                    {
                        const auto n = (int) juce::jmin ((juce::int64) blockSize, total - done);
                        offline.process (buffer, 2, n);
                        auto* out = mix.getWritePointer (0, (int) done);
                        const auto* left = buffer.getReadPointer (0);
                        const auto* right = buffer.getReadPointer (1);
                        for (int i = 0; i < n; ++i)
                            out[i] = 0.5f * (left[i] + right[i]);
                        job->progress = 0.6 * (double) (done + n) / (double) total;
                    }
                }

                if (! job->cancel)
                {
                    analysis::structure::Options options;
                    options.beatsPerBar = beatsPerBar;
                    job->map = analysis::structure::analyse (mix, rate, options, [job] { return ! job->cancel.load(); });
                }
                job->finished = true;
            });
        }

        emit ("dawSongMap", object ({ { "state", "analysing" }, { "progress", 0.0 } }));
        return error ({});
    }

    if (action == "cancel")
    {
        if (songMapJob != nullptr)
            songMapJob->cancel = true;
        return error ({});
    }

    if (action == "get")
        return describeSongMap();

    if (action == "clear")
    {
        edit.getUndoManager().beginNewTransaction ("Remove song sections");
        edit.setSongSections ({});
        return error ({});
    }

    if (action == "apply")
    {
        if (! lastSongMap.has_value())
            return error ("Map the song first.");

        const auto& map = *lastSongMap;
        const auto markers = arg (args, "markers", true), follow = arg (args, "follow", false);

        if (follow)
        {
            if (! map.hasBeats())
                return error ("No steady beat was found, so there is no performance tempo to follow.");

            // Clips tied to bars and beats would move with the new tempo map, and the
            // performance must stay where it was played.
            for (const auto& track : edit.getTracks())
                for (const auto& clip : track)
                    if (clip.hasType (ids::CLIP) && ! daw::Edit::isMidiClip (clip) && daw::Edit::isMusical (clip))
                        return error ("\"" + clip[ids::name].toString() + "\" follows the tempo (musical mode), so it would move. "
                                      "Turn musical mode off on it first, or add only the sections.");
        }

        edit.getUndoManager().beginNewTransaction (follow ? "Follow the performance" : "Song sections");
        auto leadIn = 0;
        if (follow)
        {
            std::vector<double> beats;
            for (auto b : map.beats)
                beats.push_back (b + lastSongMapOffset);

            // Bar lines start at 0 s: a performance that starts later gets whole lead-in bars.
            leadIn = edit.setTempoMapFromBeats (beats, map.firstDownbeat);
        }

        if (markers)
        {
            std::vector<daw::Edit::SectionMarker> sections;
            for (const auto& s : map.sections)
                sections.push_back ({ s.name, s.kind, s.getColour(), s.letter, s.start + lastSongMapOffset, s.end - s.start });
            edit.setSongSections (sections);
        }
        edit.getUndoManager().beginNewTransaction();

        return object ({ { "ok", true }, { "sections", markers ? (int) map.sections.size() : 0 }, { "leadInBars", leadIn } });
    }

    return error ("Unknown song map action: " + action);
}

void DawBridge::finishSongMap()
{
    auto job = std::move (songMapJob);

    if (job->cancel || job->map.cancelled)
    {
        emit ("dawSongMap", object ({ { "state", "cancelled" } }));
        return;
    }

    lastSongMap = std::move (job->map);
    lastSongMapOffset = job->offset;
    lastSongMapClip = job->clip;
    emit ("dawSongMap", describeSongMap());
}

juce::var DawBridge::describeSongMap() const
{
    if (! lastSongMap.has_value())
        return object ({ { "state", "none" } });

    const auto& map = *lastSongMap;
    juce::Array<juce::var> sections;
    for (const auto& s : map.sections)
        sections.add (object ({ { "name", s.name }, { "kind", s.kind }, { "letter", s.getLetterName() }, { "bars", s.bars },
                                { "firstBar", s.firstBar }, { "start", s.start + lastSongMapOffset }, { "end", s.end + lastSongMapOffset },
                                { "level", s.loudnessDb }, { "colour", s.getColour() } }));

    juce::Array<juce::var> barTempos;
    for (auto t : map.getBarTempos())
        barTempos.add (std::round (t * 10.0) / 10.0);

    return object ({ { "state", "ready" }, { "source", lastSongMapClip >= 0 ? "clip" : "mix" }, { "clip", lastSongMapClip },
                     { "hasBeats", map.hasBeats() }, { "bpm", map.bpm }, { "confidence", map.tempoConfidence },
                     { "drift", map.getTempoDrift() }, { "beatsPerBar", map.beatsPerBar }, { "bars", map.getNumBars() },
                     { "firstDownbeat", map.downbeats.empty() ? 0.0 : map.downbeats.front() + lastSongMapOffset },
                     { "barTempos", barTempos }, { "sections", sections } });
}

//==============================================================================
// "takes" { action, ... }: take lanes and comping.
//   show      { track, on }        unfold (or fold) the track's take lanes
//   listen    { track, take }      hear one take instead of the comp (take -1: the comp)
//   comp      { take, start, end } comp a range from a take
//   compAt    { take, time }       comp the stretch of the comp at a time -> { ok, start, end }
//   rename    { take, name }
//   remove    { take }
//   fromClip  { clip }             a copy of a clip as a new take lane -> { ok, take }
//   auto      { track }            Auto Comp: pick the best takes (track -1: every track
//                                  with two or more takes); answers come as "dawTakeComp"
//   cancel
juce::var DawBridge::handleTakes (const juce::var& args)
{
    const auto action = args["action"].toString();
    const auto trackId = arg (args, "track", -1), takeId = arg (args, "take", -1);

    if (action == "show")   { edit.setTakesShown (trackId, arg (args, "on", true)); return error ({}); }
    if (action == "listen") { edit.setListenTake (trackId, takeId); return error ({}); }
    if (action == "rename") { edit.setTakeName (takeId, args["name"].toString()); return error ({}); }
    if (action == "remove") { edit.removeTake (takeId); return error ({}); }

    if (action == "comp")
    {
        if (! edit.getTake (takeId).isValid())
            return error ("That take is gone.");
        edit.compTake (takeId, arg (args, "start", 0.0), arg (args, "end", 0.0));
        return error ({});
    }

    if (action == "compAt")
    {
        const auto [start, end] = edit.compTakeAt (takeId, arg (args, "time", 0.0));
        if (end <= start)
            return error ("This take has no audio there.");
        return object ({ { "ok", true }, { "start", start }, { "end", end } });
    }

    if (action == "fromClip")
    {
        const auto take = edit.addTakeFromClip (arg (args, "clip", -1));
        if (! take.isValid())
            return error ("Only an audio clip on a track can become a take.");
        edit.setTakesShown ((int) daw::Edit::getOwnerTrack (take)[ids::id], true);
        return object ({ { "ok", true }, { "take", (int) take[ids::id] } });
    }

    if (action == "cancel")
    {
        if (takeCompJob != nullptr)
            takeCompJob->cancel = true;
        return error ({});
    }

    if (action == "auto")
    {
        if (takeCompJob != nullptr)
            return error ("Already listening to the takes.");

        auto job = std::make_shared<TakeCompJob>();
        for (const auto& track : edit.getTracks())
            if ((trackId < 0 || (int) track[ids::id] == trackId) && edit.getTakes ((int) track[ids::id]).size() >= 2)
                job->tracks.push_back (track.createCopy());

        if (job->tracks.empty())
            return error (trackId < 0 ? "No track has two or more takes to choose from."
                                      : "This track needs two or more takes to choose from.");

        job->keyTonic = edit.getKey();
        job->keyMinor = edit.isKeyMinor();
        takeCompJob = job;

        juce::Thread::launch ([job]
        {
            const auto keepGoing = [job] { return ! job->cancel.load(); };
            for (size_t i = 0; i < job->tracks.size() && keepGoing(); ++i)
            {
                auto input = analysis::measureTakes (job->tracks[i], keepGoing);
                input.keyTonic = job->keyTonic;
                input.keyMinor = job->keyMinor;
                if (keepGoing())
                    job->plans.emplace_back ((int) job->tracks[i][ids::id], analysis::planComp (input));
                job->progress = (double) (i + 1) / (double) job->tracks.size();
            }
            job->finished = true;
        });

        emit ("dawTakeComp", object ({ { "state", "analysing" }, { "progress", 0.0 } }));
        return error ({});
    }

    return error ("Unknown takes action: " + action);
}

void DawBridge::finishTakeComp()
{
    auto job = std::move (takeCompJob);

    if (job->cancel)
    {
        emit ("dawTakeComp", object ({ { "state", "cancelled" } }));
        return;
    }

    // One undo step for the whole comp, so Ctrl+Z puts the old one back.
    edit.getUndoManager().beginNewTransaction ("Auto Comp");
    juce::Array<juce::var> tracks;

    for (const auto& [trackId, plan] : job->plans)
    {
        juce::Array<juce::var> picks;
        for (const auto& pick : plan.picks)
        {
            if (! edit.getTake (pick.takeId).isValid())
                continue; // deleted while it listened
            edit.compTake (pick.takeId, pick.start, pick.end);
            picks.add (object ({ { "start", pick.start }, { "end", pick.end }, { "take", pick.takeId }, { "name", pick.takeName },
                                 { "score", pick.score }, { "reason", pick.reason } }));
        }
        if (! plan.picks.empty())
            edit.setTakesShown (trackId, true);

        tracks.add (object ({ { "track", trackId }, { "picks", picks }, { "summary", plan.summary } }));
    }

    edit.getUndoManager().beginNewTransaction();
    emit ("dawTakeComp", object ({ { "state", "done" }, { "tracks", tracks } }));
}

void DawBridge::finishKeyDetection()
{
    auto job = std::move (keyJob);

    if (job->result.cancelled)
    {
        emit ("dawKey", object ({ { "state", "cancelled" } }));
        return;
    }

    // The harmony comes from the instruments: leave out the voices (whose melody may be
    // the very thing that's off key), unless there's nothing else.
    const auto& tracks = job->result.tracks;
    const auto songSeconds = tracks.empty() ? 0.0 : tracks.front().second.getNumFrames() * analysis::Profile::hopSeconds;

    analysis::Chroma instruments {}, everything {};
    double instrumentWeight = 0.0;
    juce::Array<juce::var> described;
    std::vector<int> used;

    for (const auto& [id, profile] : tracks)
    {
        const auto track = edit.getTrack (id);
        if (! track.isValid())
            continue;

        const auto known = autoMixRoles.find (id);
        const auto role = track.hasProperty (ids::mixRole) ? analysis::getRoleFromKey (track[ids::mixRole].toString())
                        : known != autoMixRoles.end() ? known->second
                                                      : analysis::guessRole (track[ids::name].toString(), profile, songSeconds);
        const auto isVoice = role == analysis::Role::voice || role == analysis::Role::backingVocal;
        const auto sum = profile.getChromaSum();
        const auto weight = std::accumulate (sum.begin(), sum.end(), 0.0);

        analysis::addChroma (everything, sum);
        if (! isVoice)
        {
            analysis::addChroma (instruments, sum);
            instrumentWeight += weight;
        }

        described.add (object ({ { "id", id }, { "name", track[ids::name].toString() },
                                 { "key", weight > 0.0 ? analysis::estimateKey (sum).getName() : juce::String() },
                                 { "voice", isVoice } }));
    }

    const auto useInstruments = instrumentWeight > 0.0;
    lastKey = analysis::estimateKey (useInstruments ? instruments : everything);
    for (auto& track : described)
        track.getDynamicObject()->setProperty ("used", track["key"].toString().isNotEmpty() && (! useInstruments || ! (bool) track["voice"]));
    lastKeyTracks = described;
    keyDetected = true;

    if (lastKey.isValid())
    {
        edit.getUndoManager().beginNewTransaction ("Detect key");
        edit.setKey (lastKey.key, lastKey.minor);
    }

    emit ("dawKey", describeKey());
}

//==============================================================================
// The "chords" command (the chord track, market item 9); args.action is one of:
//   detect   listen to the song without its voices (background); "dawChords" brings the
//            result, which replaces the chord track (one undo step)
//   cancel
//   put      { beat, name, from? }   a chord at a beat (replacing one there); with `from`, the
//            chord at that beat moves there. A name that isn't a chord is refused.
//   remove   { beat }
//   set      { chords: [{ beat, name }] }   the whole track (empty: no chord track)
// Every change is one undo step. The session's "chords" lists them (see describeChords).
juce::var DawBridge::handleChords (const juce::var& args)
{
    const auto action = args["action"].toString();

    const auto checkName = [] (const juce::String& name, juce::String& normal)
    {
        bool ok = false;
        const auto chord = analysis::Chord::fromName (name, &ok);
        normal = chord.isValid() ? chord.getName() : juce::String ("N.C.");
        return ok;
    };
    const auto notAChord = [] (const juce::String& name)
    {
        return error ("\"" + name.trim() + "\" isn't a chord name. Try C, Am, G7, Fmaj7, Dm7, Bdim, Dsus4, D/F# or N.C. (no chord).");
    };

    if (action == "detect")
    {
        if (chordsJob != nullptr)
            return error ("Already listening for the chords.");

        // The song without its voices (tagged, or with autotune or harmonies on them) and drums.
        daw::Edit backing;
        backing.replaceState (edit.getState().createCopy());
        auto playing = 0;
        for (const auto& track : backing.getTracks())
        {
            const auto role = track.hasProperty (ids::mixRole) ? analysis::getRoleFromKey (track[ids::mixRole].toString())
                                                               : analysis::guessRoleFromName (track[ids::name].toString()).value_or (analysis::Role::other);
            auto voice = role == analysis::Role::voice || role == analysis::Role::backingVocal || role == analysis::Role::drums;
            for (const auto& insert : daw::Edit::getInserts (track))
                voice = voice || insert[ids::type].toString() == "pitch";

            const auto id = (int) track[ids::id];
            backing.setTrackSolo (id, false);
            if (voice)
                backing.setTrackMute (id, true);
            else if (! (bool) track[ids::mute])
                for (const auto& clip : track)
                    playing += clip.hasType (ids::CLIP) ? 1 : 0;
        }
        if (playing == 0)
            return error ("Add a track with chords on it (not only voices or drums) first.");

        engine.captureInstrumentStates(); // the render loads its own instruments from these
        const auto rate = engine.getSampleRate() > 0.0 ? engine.getSampleRate() : 48000.0;
        daw::Exporter::Settings settings;
        settings.sampleRate = rate;
        settings.bitDepth = 32;
        settings.tail = 0.0;
        auto exporter = std::make_shared<daw::Exporter> (backing, settings); // snapshot on this thread
        const auto key = edit.getKey();
        const analysis::KeyEstimate songKey = [&]
        {
            analysis::KeyEstimate k;
            if (key >= 0)
            {
                k.key = key;
                k.minor = edit.isKeyMinor();
            }
            return k;
        }();

        auto job = std::make_shared<ChordsJob>();
        chordsJob = job;
        juce::Thread::launch ([job, exporter, rate, songKey]
        {
            const auto file = juce::File::createTempFile (".wav");
            const auto result = exporter->exportMix (file, [job] (double p) { job->progress = 0.8 * p; return ! job->cancel.load(); });
            if (result.error.isNotEmpty())
                job->error = result.error;
            else if (! result.cancelled && ! job->cancel)
            {
                juce::AudioFormatManager formats;
                formats.registerBasicFormats();
                if (std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file)); reader != nullptr)
                {
                    juce::AudioBuffer<float> audio ((int) reader->numChannels, (int) reader->lengthInSamples);
                    reader->read (&audio, 0, audio.getNumSamples(), 0, true, true);
                    const auto keepGoing = [job] { return ! job->cancel.load(); };
                    for (const auto& segment : analysis::detectChords (audio, rate, songKey.isValid() ? &songKey : nullptr, keepGoing))
                        job->chords.emplace_back ((double) segment.start / rate, segment.chord);
                }
                else
                    job->error = "The song couldn't be listened to.";
            }
            file.deleteFile();
            job->progress = 1.0;
            job->finished = true;
        });

        emit ("dawChords", object ({ { "state", "analysing" }, { "progress", 0.0 } }));
        return error ({});
    }

    if (action == "cancel")
    {
        if (chordsJob != nullptr)
            chordsJob->cancel = true;
        return error ({});
    }

    if (action == "put")
    {
        juce::String name;
        if (! checkName (args["name"].toString(), name))
            return notAChord (args["name"].toString());

        const auto beat = juce::jmax (0.0, arg (args, "beat", 0.0));
        auto marks = edit.getChords();
        if (args.hasProperty ("from"))
        {
            const auto from = arg (args, "from", 0.0);
            marks.erase (std::remove_if (marks.begin(), marks.end(), [from] (const daw::Edit::ChordMark& m) { return std::abs (m.beat - from) < 1.0e-3; }),
                         marks.end());
        }
        marks.push_back ({ beat, name });
        edit.setChords (std::move (marks));
        return error ({});
    }

    if (action == "remove")
    {
        edit.removeChordAt (arg (args, "beat", 0.0));
        return error ({});
    }

    if (action == "set")
    {
        std::vector<daw::Edit::ChordMark> marks;
        if (const auto* list = args["chords"].getArray())
            for (const auto& item : *list)
            {
                juce::String name;
                if (! checkName (item["name"].toString(), name))
                    return notAChord (item["name"].toString());
                marks.push_back ({ juce::jmax (0.0, (double) item.getProperty ("beat", 0.0)), name });
            }
        edit.setChords (std::move (marks));
        return error ({});
    }

    return error ("Unknown chords action: " + action);
}

void DawBridge::finishChords()
{
    auto job = std::move (chordsJob);
    if (job->cancel)
    {
        emit ("dawChords", object ({ { "state", "cancelled" } }));
        return;
    }
    if (job->error.isNotEmpty())
    {
        emit ("dawChords", object ({ { "state", "error" }, { "error", job->error } }));
        return;
    }

    // Each chord from the beat nearest where it was heard; a beat keeps the last one, and
    // a chord the same as the one before it adds nothing.
    const auto tempo = edit.getTempoMap();
    std::vector<daw::Edit::ChordMark> marks;
    for (const auto& [seconds, chord] : job->chords)
    {
        const auto beat = std::max (0.0, std::round (tempo.toBeats (seconds)));
        const auto name = chord.getName();
        if (! marks.empty() && std::abs (marks.back().beat - beat) < 1.0e-6)
            marks.pop_back();
        if (marks.empty() || marks.back().name != name)
            marks.push_back ({ beat, name });
    }

    if (marks.empty())
    {
        emit ("dawChords", object ({ { "state", "error" }, { "error", "No chords were heard. Chords come from the tracks that aren't voices or drums." } }));
        return;
    }

    edit.getUndoManager().beginNewTransaction ("Detect chords");
    edit.setChords (marks);
    edit.getUndoManager().beginNewTransaction();
    emit ("dawChords", object ({ { "state", "done" }, { "count", (int) marks.size() }, { "chords", describeChords() } }));
}

// The chord track for the page: [{ beat, time (seconds), name (as typed, tidied), chord
// (true when it names one; false for N.C. or a name that no longer reads), root (0..11 or -1),
// mask (its pitch classes as bits, bit 0 = C) }].
juce::var DawBridge::describeChords() const
{
    juce::Array<juce::var> list;
    const auto tempo = edit.getTempoMap();
    for (const auto& mark : edit.getChords())
    {
        bool ok = false;
        const auto chord = analysis::Chord::fromName (mark.name, &ok);
        list.add (object ({ { "beat", mark.beat }, { "time", tempo.toSeconds (mark.beat) },
                            { "name", ok ? (chord.isValid() ? chord.getName() : juce::String ("N.C.")) : mark.name },
                            { "chord", chord.isValid() }, { "root", chord.root }, { "mask", chord.getMask() } }));
    }
    return list;
}

//==============================================================================
// The "guide" command (the practice guide: notes to sing along to, shown as a lane under the ruler);
// args.action is one of:
//   set     { name?, notes: [[start, end, pitch], ...] }   the whole guide (seconds of the timeline)
//   shift   { by }                                         moves every note by `by` seconds
//   clear   removes it
// Every change is one undo step. The session's "guide" is { name, notes: [start, end, pitch, ...] } or null.
juce::var DawBridge::handleGuide (const juce::var& args)
{
    const auto action = args["action"].toString();
    auto guide = edit.getGuide();
    if (action == "clear")
    {
        guide = {};
    }
    else if (action == "shift")
    {
        const auto by = (double) args["by"];
        for (auto& n : guide.notes)
        {
            n.start += by;
            n.end += by;
        }
        if (! guide.notes.empty() && guide.notes.front().start < 0.0)
            return error ("The guide can't start before the beginning of the song.");
    }
    else if (action == "set")
    {
        guide = {};
        guide.name = args["name"].toString();
        if (const auto* list = args["notes"].getArray())
            for (const auto& item : *list)
                if (const auto* values = item.getArray(); values != nullptr && values->size() >= 3)
                    guide.notes.push_back ({ (double) (*values)[0], (double) (*values)[1], (float) (double) (*values)[2] });
    }
    else
        return error ("guide: action is set, shift or clear.");

    edit.setGuide (std::move (guide));
    return object ({ { "ok", true }, { "guide", describeGuide() } });
}

// A practice track from a MIDI file: its melody (the non-drum part with the highest average pitch among
// the busier ones: a lead sits above the accompaniment) as the guide, on the file's own tempo.
juce::var DawBridge::guideFromMidi (const juce::File& file, double start)
{
    daw::midifile::Song song;
    juce::String reason;
    if (! daw::midifile::read (file, song, reason))
        return error (reason);

    size_t busiest = 0;
    for (const auto& part : song.parts)
        if (! part.drums)
            busiest = juce::jmax (busiest, part.notes.size());

    const daw::midifile::Part* lead = nullptr;
    auto leadPitch = -1.0;
    for (const auto& part : song.parts)
    {
        if (part.drums || part.notes.empty() || part.notes.size() * 2 < busiest)
            continue;
        auto sum = 0.0;
        for (const auto& n : part.notes)
            sum += n.pitch;
        const auto mean = sum / (double) part.notes.size();
        if (mean > leadPitch)
        {
            leadPitch = mean;
            lead = &part;
        }
    }
    if (lead == nullptr)
        return error ("There is no melody to sing in " + file.getFileName() + " (only drums?).");

    const daw::TempoMap fileTempo (song.tempo.empty() ? edit.getTempoMap().getPoints() : song.tempo);
    if (start < 0.0)
        start = (double) engine.getPosition() / engine.getSampleRate();

    // One voice: where two notes sound together the later one cuts the earlier short.
    std::vector<daw::Edit::GuideNote> notes;
    for (const auto& n : lead->notes)
        notes.push_back ({ start + fileTempo.toSeconds (n.beat), start + fileTempo.toSeconds (n.beat + n.beats), (float) n.pitch });
    std::stable_sort (notes.begin(), notes.end(), [] (const auto& a, const auto& b) { return a.start < b.start; });
    for (size_t i = 0; i + 1 < notes.size(); ++i)
        notes[i].end = juce::jmin (notes[i].end, notes[i + 1].start);
    notes.erase (std::remove_if (notes.begin(), notes.end(), [] (const auto& n) { return n.end - n.start < 0.02; }), notes.end());
    if (notes.empty())
        return error ("There is no melody to sing in " + file.getFileName() + ".");

    setPracticeGuide (lead->name.isNotEmpty() ? lead->name : file.getFileNameWithoutExtension(), notes);
    return object ({ { "ok", true }, { "guide", describeGuide() }, { "notes", (int) notes.size() } });
}

void DawBridge::setPracticeGuide (const juce::String& name, const std::vector<daw::Edit::GuideNote>& notes)
{
    daw::Edit::Guide guide;
    guide.name = name;
    guide.notes = notes;
    edit.getUndoManager().beginNewTransaction ("Practice guide");
    edit.setGuide (std::move (guide));
    edit.getUndoManager().beginNewTransaction();
}

juce::var DawBridge::describeGuide() const
{
    const auto guide = edit.getGuide();
    if (guide.isEmpty())
        return {};
    juce::Array<juce::var> flat;
    for (const auto& n : guide.notes)
    {
        flat.add (std::round (n.start * 1000.0) / 1000.0);
        flat.add (std::round (n.end * 1000.0) / 1000.0);
        flat.add (std::round (n.pitch * 100.0f) / 100.0f);
    }
    return object ({ { "name", guide.name }, { "notes", flat } });
}

//==============================================================================
// "fitChain" { action, track }: fit the track's chain to its voice (vocal effects V5).
// The chain's effects and character stay; only what depends on how loud the voice and
// the room arrive is set (analysis::fit): the chain's input gain (the voice to -18 LUFS,
// where the factory vocal chains are set), the gates' and Classic de-essers' thresholds.
//   analyse   listen to the track's clips (background, shared cache); "dawFit" brings
//             { state: "done", track, changes [{ module, text }], notes } (one undo step) or
//             { state: "error", error }
//   cancel
juce::var DawBridge::handleFit (const juce::var& args)
{
    const auto action = args["action"].toString();

    if (action == "cancel")
    {
        if (fitJob != nullptr)
            fitJob->cancel = true;
        return error ({});
    }

    if (action != "analyse")
        return error ("Unknown fit action: " + action);

    if (fitJob != nullptr)
        return error ("Already listening to a track.");

    const auto trackId = arg (args, "track", -1);
    const auto track = edit.getTrack (trackId);
    if (! track.isValid())
        return error ("Fit to this track works on an audio track.");
    if (daw::Edit::isMidiTrack (track))
        return error ("Fit to this track works on an audio track with a voice on it.");

    bool hasAudio = false;
    for (const auto& clip : track)
        hasAudio = hasAudio || (clip.hasType (ids::CLIP) && ! daw::Edit::isMidiClip (clip));
    if (! hasAudio)
        return error ("Record or import the voice on this track first.");

    auto job = std::make_shared<FitJob>();
    job->track = trackId;
    auto analyser = std::make_shared<analysis::SessionAnalyser> (edit, analysis::SessionAnalyser::Point::source, false,
                                                                 engine.getSampleRate());
    fitJob = job;

    juce::Thread::launch ([analyser, job, cache = profileCache]
    {
        job->result = analyser->run ([job] (double p) { job->progress = p; return ! job->cancel.load(); }, cache.get());
        job->finished = true;
    });

    emit ("dawFit", object ({ { "state", "analysing" }, { "track", trackId }, { "progress", 0.0 } }));
    return error ({});
}

void DawBridge::finishFit()
{
    auto job = std::move (fitJob);
    if (job->result.cancelled)
    {
        emit ("dawFit", object ({ { "state", "cancelled" }, { "track", job->track } }));
        return;
    }

    const auto fail = [&] (const juce::String& message)
    {
        emit ("dawFit", object ({ { "state", "error" }, { "track", job->track }, { "error", message } }));
    };

    const auto track = edit.getTrack (job->track);
    const auto inserts = daw::Edit::getInserts (track);
    const analysis::Profile* profile = nullptr;
    for (const auto& [id, measured] : job->result.tracks)
        if (id == job->track)
            profile = &measured;
    if (! track.isValid() || ! inserts.isValid() || profile == nullptr)
        return fail ("The track isn't there any more.");

    const auto isOn = [] (const juce::ValueTree& insert, const char* id) { return (float) insert.getProperty (id, 0.0f) >= 0.5f; };

    analysis::fit::Chain current;
    current.inputGainDb = (float) track.getProperty (ids::inGain, 0.0f);
    current.minInputDb = -daw::Edit::maxChainGain;
    current.maxInputDb = daw::Edit::maxChainGain;
    std::vector<juce::ValueTree> gates, deEssers;
    for (const auto& insert : inserts)
    {
        const auto type = insert[ids::type].toString();
        if (type == "gate" && isOn (insert, "gateOn"))
            gates.push_back (insert);
        else if (type == "deEsser" && isOn (insert, "deessOn") && (float) insert.getProperty ("deessMode", 0.0f) < 0.5f)
            deEssers.push_back (insert);
        else if (type == "denoise" && isOn (insert, "denoiseOn"))
            current.denoise = true;
    }
    current.gate = ! gates.empty();
    current.classicDeEsser = ! deEssers.empty();

    auto fitted = analysis::fit::plan (*profile, current);
    if (fitted.error.isNotEmpty())
        return fail (fitted.error);

    edit.getUndoManager().beginNewTransaction ("Fit to this track");
    if (! juce::approximatelyEqual (fitted.inputGainDb, current.inputGainDb))
        edit.setChainGain (job->track, false, fitted.inputGainDb);
    for (const auto& [valueId, value] : fitted.values)
        for (const auto& insert : valueId == "gateThreshold" ? gates : deEssers)
            edit.setInsertValue (insert[ids::id], valueId, value);

    if (current.denoise)
        fitted.notes.add ("The denoiser learns the room by itself as the track plays.");
    fitted.notes.add ("Everything else in the chain stays as it was.");

    juce::Array<juce::var> changes, notes;
    for (const auto& [module, text] : fitted.changes)
        changes.add (object ({ { "module", module }, { "text", text } }));
    for (const auto& note : fitted.notes)
        notes.add (note);
    emit ("dawFit", object ({ { "state", "done" }, { "track", job->track }, { "changes", changes }, { "notes", notes },
                              { "trim", fitted.trimDb }, { "voice", fitted.voiceLufs } }));
}

juce::var DawBridge::describeKey() const
{
    if (! keyDetected)
        return object ({ { "state", "none" } });

    juce::Array<juce::var> chroma;
    for (auto value : lastKey.chroma)
        chroma.add (value);

    return object ({ { "state", "ready" }, { "key", lastKey.key }, { "minor", lastKey.minor }, { "name", lastKey.getName() },
                     { "confidence", lastKey.confidence },
                     { "runnerUp", analysis::KeyEstimate::getName (lastKey.runnerUpKey, lastKey.runnerUpMinor) },
                     { "tuningCents", lastKey.tuningCents }, { "chroma", chroma }, { "tracks", lastKeyTracks } });
}

int DawBridge::setAutotunesToKey()
{
    const auto tonic = edit.getKey();
    const auto minor = edit.isKeyMinor();
    if (tonic < 0)
        return 0;

    // Keep a scale that already fits the mode (a minor pentatonic for a minor song);
    // anything else becomes plain Major or Minor.
    const auto& names = fx::PitchEngine::getScaleNames();
    const juce::StringArray minorScales { "Minor", "Harmonic Minor", "Minor Pentatonic", "Blues" };
    const juce::StringArray majorScales { "Major", "Major Pentatonic" };
    const auto& fitting = minor ? minorScales : majorScales;

    edit.getUndoManager().beginNewTransaction ("Autotune to the song's key");
    int count = 0;

    auto owners = edit.getTracks();
    owners.add (edit.getMaster());

    for (const auto& owner : owners)
    {
        const auto inserts = daw::Edit::getInserts (owner);
        for (int i = 0; i < inserts.getNumChildren(); ++i)
        {
            const auto insert = inserts.getChild (i);
            if (insert[ids::type].toString() != fx::getModuleKey (fx::ModuleType::pitch))
                continue;

            const auto id = (int) insert[ids::id];
            const auto scale = names[juce::roundToInt (number (insert, "tuneScale"))];
            edit.setInsertValue (id, "tuneKey", (float) tonic);
            if (! fitting.contains (scale))
                edit.setInsertValue (id, "tuneScale", (float) names.indexOf (minor ? "Minor" : "Major"));
            ++count;
        }
    }

    return count;
}

// The "autoMix" command; args.action is one of:
//   analyse {style, effects}  listen to every track (background); "dawAutoMix" brings the plan.
//                       With effects.split, first split the instrumental into stems
//                       ("dawAutoMix" { state: "splitting", phase, progress })
//   reference           refused: Auto Mix doesn't change the master (mastering is its own flow)
//   tags                which role each track has before listening (describeAutoMixTags)
//   tag {track, role}   tag a track: a role key (analysis::getRoleKey), or "auto" to guess
//                       from its name and sound again. Saved with the project.
//   replan {style, mode, focus, effects, roles: {trackId: role key}}  (roles also saved as the tracks' tags)
//                       mode: "mix" (the whole song), "fit" (focus into the backing), "clean"
//                       (clean & polish focus only) or "master" (a mastering chain on the master,
//                       towards masterLufs); focus: a track id (0: the lead voice).
//                       analyse takes mode and focus too.
//                       effects: {eq, compressor, deEsser, reverb, saturation, echo, exciter,
//                       width}, the effects it may add; normalize, split (see MixOptions)
//   apply {amount, replace}  write the plan as one undo step ("Auto Mix"); with replace,
//                       first undo the Auto Mix just applied (to change the amount)
//   compare {after}     undo or redo the last Auto Mix, to hear before and after
//   keep                what's in the mix now is final: clears the plan, the undo step stays
//   discard             undo what was tried (if it is in the mix) and clear the plan
//   cancel
juce::var DawBridge::handleAutoMix (const juce::var& args, Complete& complete)
{
    (void) complete;
    auto& undo = edit.getUndoManager();
    const auto action = args["action"].toString();

    if (action == "cancel")
    {
        if (autoMixJob != nullptr)
            autoMixJob->cancel = true;
        if (stemJob != nullptr && stemJob->autoMix)
            stemJob->cancel = true;
        return error ({});
    }

    if (action == "reference")
        return error ("Auto Mix no longer changes the master. Matching a reference belongs to mastering.");

    if (action == "analyse")
    {
        if (autoMixJob != nullptr)
            return error ("Auto Mix is already listening.");
        if (edit.getTracks().isEmpty() || engine.getLength() <= 0)
            return error ("Record or import something first.");

        if (args.hasProperty ("style"))
            autoMixStyle = styleFromKey (args["style"].toString());
        readAutoMixEffects (args["effects"]);
        readAutoMixMode (args);

        if (action == "analyse")
        {
            autoMixSplitNote = {};
            if (autoMixSplit && startAutoMixSplit())
                return error ({}); // listens once the stems are in
            startAutoMix ({});
            return error ({});
        }
    }

    if (action == "replan")
    {
        if (args.hasProperty ("style"))
            autoMixStyle = styleFromKey (args["style"].toString());
        readAutoMixEffects (args["effects"]);
        readAutoMixMode (args);

        // A role picked here is also the track's tag, for next time.
        if (auto* roles = args["roles"].getDynamicObject())
            for (const auto& property : roles->getProperties())
            {
                const auto trackId = property.name.toString().getIntValue();
                const auto role = analysis::getRoleFromKey (property.value.toString());
                if (autoMixRoles.count (trackId) == 0 || autoMixRoles[trackId] != role)
                    autoMixCorrection.reset(); // measured for other roles: listen again to correct
                autoMixRoles[trackId] = role;
                if (auto track = edit.getTrack (trackId); track.isValid())
                    track.setProperty (ids::mixRole, analysis::getRoleKey (autoMixRoles[trackId]), nullptr);
            }

        // Priority (Front / Normal / Back) is a tag of the track too.
        if (auto* priorities = args["priorities"].getDynamicObject())
            for (const auto& property : priorities->getProperties())
                if (auto track = edit.getTrack (property.name.toString().getIntValue()); track.isValid())
                {
                    const auto priority = analysis::getPriorityFromKey (property.value.toString());
                    if (priority == analysis::Priority::normal)
                        track.removeProperty (ids::mixPriority, nullptr);
                    else
                        track.setProperty (ids::mixPriority, analysis::getPriorityKey (priority), nullptr);
                }

        autoMixReference = false;
        replanAutoMix();
        return describeAutoMix();
    }

    // The plan this project was saved with, when nothing is listened to yet.
    if (action == "state")
    {
        restoreAutoMixState();
        if (autoMixPlan.moves.empty())
            return object ({ { "ok", true }, { "state", "none" } });
        return describeAutoMix();
    }

    // Ticks, sliders or Amount changed: while the plan is written, it's written again with
    // them (the song keeps playing), otherwise they're kept for Apply.
    if (action == "audition")
    {
        readAutoMixAudition (args);
        if (autoMixApplied && ! autoMixDirty)
            return applyAutoMix (true);
        saveAutoMixState();
        return error ({});
    }

    if (action == "tags")
        return describeAutoMixTags();

    if (action == "tag")
    {
        auto track = edit.getTrack (arg (args, "track", -1));
        if (! track.isValid())
            return error ("That track is gone.");

        // { track, priority }: Front, Normal or Back, nothing else changes.
        if (args.hasProperty ("priority"))
        {
            const auto priority = analysis::getPriorityFromKey (args["priority"].toString());
            if (priority == analysis::Priority::normal)
                track.removeProperty (ids::mixPriority, nullptr);
            else
                track.setProperty (ids::mixPriority, analysis::getPriorityKey (priority), nullptr);
            if (! args.hasProperty ("role"))
                return describeAutoMixTags();
        }

        // "auto" forgets the tag: Auto Mix guesses again from the name and the sound.
        const auto key = args["role"].toString();
        if (key == "auto" || key.isEmpty())
        {
            track.removeProperty (ids::mixRole, nullptr);
            autoMixRoles.erase ((int) track[ids::id]);
        }
        else
        {
            const auto role = analysis::getRoleFromKey (key);
            track.setProperty (ids::mixRole, analysis::getRoleKey (role), nullptr);
            autoMixRoles[(int) track[ids::id]] = role;
        }
        return describeAutoMixTags();
    }

    if (action == "apply")
    {
        readAutoMixAudition (args);
        return applyAutoMix (arg (args, "replace", false));
    }

    // Keep: what's heard now is final. The list is cleared; the change stays as one undo step.
    if (action == "keep")
    {
        if (! autoMixApplied || undo.getUndoDescription() != autoMixUndoName)
            return error ("Try the changes on the mix first, with the mix after Auto Mix playing.");

        // { version: true }: also keep it as a mix version of its own (Edit::addMixVersionAfterChange),
        // so several runs can be compared by ear. The version you were on keeps the mix from
        // before; with none yet, that mix becomes "Before Auto Mix".
        if (arg (args, "version", false))
        {
            undo.undo();
            const auto before = edit.captureMix();
            undo.redo();
            if (undo.getUndoDescription() != autoMixUndoName)
                return error ("Couldn't keep it as a version.");

            const auto master = autoMixOptions.mode == analysis::MixMode::master;
            const juce::String stem = master ? "Master" : "Auto Mix";
            int count = 1;
            for (const auto& mix : edit.getMixVersions())
                if (mix[ids::name].toString().startsWith (stem + " "))
                    ++count;
            const auto dot = juce::String (juce::CharPointer_UTF8 (" \xc2\xb7 ")); // " · "
            auto name = args["name"].toString().trim();
            if (name.isEmpty())
            {
                name = stem + " " + juce::String (count);
                if (autoMixOptions.mode == analysis::MixMode::mix)
                    name << dot << analysis::getStyleName (autoMixStyle);
                else if (! master)
                    name << dot << (autoMixOptions.mode == analysis::MixMode::fit ? "Fit" : "Clean");
            }
            undo.beginNewTransaction ("Keep as a mix version");
            const auto made = edit.addMixVersionAfterChange (before, name, master ? "Before mastering" : "Before Auto Mix");
            clearAutoMix();
            return object ({ { "ok", true }, { "version", (int) made[ids::id] }, { "name", made[ids::name] } });
        }

        clearAutoMix();
        return error ({});
    }

    // Forget: the panel closed, or opened on a list that was only planned. Clears the list
    // unless its changes are in the mix (tried, not kept), which only Keep or Discard ends.
    if (action == "forget")
    {
        if (autoMixJob == nullptr && ! autoMixApplied)
            clearAutoMix();
        return object ({ { "ok", true }, { "cleared", autoMixPlan.moves.empty() } });
    }

    // Discard: take back what was tried (when it is in the mix) and clear the list.
    if (action == "discard")
    {
        if (autoMixApplied && undo.getUndoDescription() == autoMixUndoName)
            undo.undo();
        clearAutoMix();
        return error ({});
    }

    if (action == "compare")
    {
        const auto after = arg (args, "after", true);
        if (after && undo.getRedoDescription() == autoMixUndoName)
            undo.redo();
        else if (! after && undo.getUndoDescription() == autoMixUndoName)
            undo.undo();

        autoMixApplied = undo.getUndoDescription() == autoMixUndoName;

        return object ({ { "ok", true }, { "after", undo.getUndoDescription() == autoMixUndoName } });
    }

    return error ("Unknown Auto Mix action: " + action);
}

// The local MCP server (src/McpServer.h), for AI programs that drive the app through the actions.
bool DawBridge::startMcpServer()
{
    mcp::Backend backend;
    backend.serverName = "micfx";
    backend.serverVersion = "1";
    backend.instructions = "MicFX is a voice-first recording and mixing app. Call session.summary first to see the project, then use the "
                           "actions. Tracks can be named by number, name, role (voice, instrumental, guitar...) or \"selected\". "
                           "Every change is one undo step (history.undo).";
    backend.listActions = [this]
    {
        // The catalogue never changes after start-up, so it is safe to read from a connection thread.
        return actions->list();
    };
    backend.runAction = [this, aliveFlag = alive] (const juce::String& name, const juce::var& args)
    {
        struct Call { juce::WaitableEvent done; juce::var result; };
        auto call = std::make_shared<Call>();
        juce::MessageManager::callAsync ([this, aliveFlag, call, name, args]
        {
            if (! *aliveFlag) { call->result = juce::var(); call->done.signal(); return; }
            actions->run (name, args, [call] (juce::var r) { call->result = std::move (r); call->done.signal(); });
        });

        // Long actions (Auto Mix listening) can take minutes; give up when the app is closing.
        for (int waited = 0; waited < 30 * 60 * 10; ++waited)
        {
            if (call->done.wait (100))
                return call->result.isVoid() ? object ({ { "ok", false }, { "error", "MicFX is closing." } }) : call->result;
            if (! *aliveFlag)
                break;
        }
        return object ({ { "ok", false }, { "error", "The action didn't finish in time. It may still be running in MicFX." } });
    };

    auto server = std::make_unique<McpServer> (std::move (backend));
    if (! server->start (settings.getIntValue ("mcpPort", 0), settings.getValue ("mcpToken")))
        if (! server->start (0, settings.getValue ("mcpToken")))
            return false;

    settings.setValue ("mcpPort", server->getPort());
    if (! McpServer::writeDiscoveryFile (server->getPort(), settings.getValue ("mcpToken")))
        return false;
    mcpServer = std::move (server);
    return true;
}

// { action: "state" } | { action: "set", on } | { action: "copy" } | { action: "newToken" }
juce::var DawBridge::handleAiControl (const juce::var& args)
{
    const auto action = args["action"].toString();
    auto problem = juce::String();

    if (settings.getValue ("mcpToken").isEmpty())
        settings.setValue ("mcpToken", McpServer::makeToken());

    if (action == "set")
    {
        const auto on = (bool) args["on"];
        settings.setValue ("dawMcpOn", on);
        if (! on)
        {
            mcpServer.reset();
            McpServer::removeDiscoveryFile();
        }
        else if (mcpServer == nullptr && ! startMcpServer())
            problem = "Couldn't start the local server (no free port, or the folder for its key file isn't writable).";
        settings.saveIfNeeded();
    }
    else if (action == "newToken")
    {
        // A new key: AI programs that held the old one are refused until they read the file again.
        settings.setValue ("mcpToken", McpServer::makeToken());
        if (mcpServer != nullptr)
        {
            mcpServer.reset();
            if (! startMcpServer())
                problem = "Couldn't restart the local server.";
        }
        settings.saveIfNeeded();
    }

    const auto helper = juce::File::getSpecialLocation (juce::File::currentExecutableFile).getSiblingFile ("micfx-mcp");
    auto* config = new juce::DynamicObject();
    auto* server = new juce::DynamicObject();
    server->setProperty ("command", helper.getFullPathName());
    auto* servers = new juce::DynamicObject();
    servers->setProperty ("micfx", juce::var (server));
    config->setProperty ("mcpServers", juce::var (servers));
    const auto configText = juce::JSON::toString (juce::var (config), false);

    if (action == "copy")
        juce::SystemClipboard::copyTextToClipboard (configText);

    return object ({ { "ok", problem.isEmpty() }, { "error", problem }, { "on", mcpServer != nullptr },
                     { "port", mcpServer != nullptr ? mcpServer->getPort() : 0 },
                     { "helperFound", helper.existsAsFile() }, { "command", helper.getFullPathName() }, { "config", configText } });
}

void DawBridge::handle (const juce::String& command, const juce::var& args, Complete complete)
{
    // Failures show in the page as a toast; log them too, so they're in the terminal.
    complete = [command, inner = std::move (complete)] (juce::var result)
    {
        if (result.isObject() && ! (bool) result.getProperty ("ok", true) && result["error"].toString().isNotEmpty())
            juce::Logger::writeToLog ("[MicFX DAW] " + command + ": " + result["error"].toString());
        inner (std::move (result));
    };

    auto& undo = edit.getUndoManager();

    // The track (or master, 0) whose inserts are on screen gets live readings in
    // "dawStatus" (-1: none). Not an edit.
    if (command == "watchInserts") { watchedTrack = arg (args, "track", -1); complete (object ({ { "ok", true } })); return; }

    // The page's view state (zoom, scroll, selection...), kept in the project. Not an edit.
    if (command == "viewState")
    {
        edit.getState().setProperty (ids::viewState, args["view"].toString(), nullptr);
        complete (object ({ { "ok", true } }));
        return;
    }

    if (command == "aiControl") { complete (handleAiControl (args)); return; }

    // The action layer: its actions make their own undo step.
    if (command == "actions.list") { complete (actions->list()); return; }
    if (command == "actions.run")  { actions->run (args["name"].toString(), args["args"], std::move (complete)); return; }

    // Each command is one undo step, unless it continues a drag (args.continue). The step
    // is named for the Undo button and the toasts ("Undo move clip").
    if (! arg (args, "continue", false))
        undo.beginNewTransaction (describeUndoStep (command, args));

    const auto id = arg (args, "id", -1);
    const auto ok = [&] { complete (error ({})); };

    if (handleMidi (command, args, complete))
        return;

    if (handlePatterns (command, args, complete))
        return;

    if (command == "session")               { complete (describeSession()); return; }
    if (command == "mode")                  { setMode (arg (args, "daw", false)); ok(); return; }
    if (command == "undo")
    {
        // { steps }: back several steps at once (the undo history menu).
        for (int i = juce::jlimit (1, 100, (int) arg (args, "steps", 1)); --i >= 0 && undo.canUndo();)
            undo.undo();
        ok();
        return;
    }
    if (command == "redo")                  { undo.redo(); ok(); return; }
    if (command == "peaks")
    {
        // With a clip id, the audio that clip plays (warped and transposed); else the plain file.
        const auto clip = edit.getClip (arg (args, "clip", -1));
        const auto file = clip.isValid() ? juce::File (clip[ids::file].toString()) : juce::File (args["file"].toString());
        const auto settings = clip.isValid() ? daw::Edit::getWarpSettings (clip) : daw::warp::Settings();
        complete (args.hasProperty ("seconds") ? getDetailPeaks (file, arg (args, "start", 0.0), arg (args, "end", 0.0), arg (args, "seconds", 0.0), settings)
                                               : getPeaks (file, settings));
        return;
    }

    // How far a clip's rendered copy has got: { ready, ranges } (the stretches still to
    // come, [from, to] seconds into the copy), so the page can shade just those.
    if (command == "renderState")
    {
        const auto clip = edit.getClip (id);
        if (! clip.isValid() || daw::Edit::isMidiClip (clip))
        {
            complete (error ("No such audio clip"));
            return;
        }
        const juce::File file (clip[ids::file].toString());
        const auto settings = engine.getPlaybackSettings (clip); // with a preview being dragged, if any
        auto& pool = engine.getAudioPool();
        const auto ready = pool.get (file, settings) != nullptr && pool.isReady (file, settings);
        complete (object ({ { "ok", true }, { "ready", ready },
                            { "ranges", describeRanges (ready ? std::vector<std::pair<double, double>>() : pool.getRenderingRanges (file, settings)) } }));
        return;
    }

    //================================================================ tracks
    if (command == "addTrack")
    {
        const auto track = edit.addTrack (arg (args, "name", juce::String ("Track ") + juce::String (edit.getTracks().size() + 1)));
        // It starts with your default chain for audio tracks, if you saved one.
        if (const auto chain = processor.getLibrary().getDefaultChain(); chain.isValid() && track.isValid())
        {
            juce::Array<juce::ValueTree> trees;
            for (const auto& insert : chain)
                trees.add (insert);
            const auto copies = edit.pasteInsertTrees (trees, track[ids::id], -1);
            if (const auto macros = chain.getChildWithName (ids::MACROS); macros.isValid())
                edit.setChainMacros (track[ids::id], macros, copies);
        }
        complete (track[ids::id]);
        return;
    }

    // (Plugins' current settings into the tree first, so the copies get them.)
    if (command == "duplicateTrack") { engine.captureInstrumentStates(); complete (edit.duplicateTrack (id)); return; }
    // { from, to }: replaces `to`'s chain with a copy of `from`'s. With `index` (-1: the
    // end) or `ids` (inserts from anywhere; default: all of `from`'s), the copies go in at
    // that slot and what's there stays. -> the copies' ids.
    if (command == "pasteInserts")
    {
        engine.captureInstrumentStates();
        const auto to = arg (args, "to", -1);

        if (! args.hasProperty ("index") && ! args.hasProperty ("ids"))
        {
            edit.copyInserts (arg (args, "from", -1), to);
            ok();
            return;
        }

        // { rack, chain } in place of `to`: into a rack's chain.
        const auto pasteTarget = args.hasProperty ("rack") ? edit.getRackChainInserts (arg (args, "rack", -1), arg (args, "chain", 0))
                                                           : daw::Edit::getInserts (edit.getChannel (to));

        // clipboard: what copyDevices kept.
        if ((bool) args.getProperty ("clipboard", false))
        {
            juce::Array<juce::var> copies;
            for (const auto& copy : edit.pasteInsertTreesInto (deviceClipboard, pasteTarget, arg (args, "index", -1)))
                copies.add ((int) copy[ids::id]);
            complete (object ({ { "ok", ! copies.isEmpty() }, { "error", copies.isEmpty() ? juce::String ("Copy an effect first") : juce::String() },
                                { "inserts", copies } }));
            return;
        }

        juce::Array<int> insertIds;
        if (const auto* list = args["ids"].getArray())
            for (const auto& insertId : *list)
                insertIds.add ((int) insertId);
        else
            for (const auto& insert : daw::Edit::getInserts (edit.getChannel (arg (args, "from", -1))))
                insertIds.add ((int) insert[ids::id]);

        juce::Array<juce::var> copies;
        juce::Array<juce::ValueTree> sources; // all copied first, so a chain pasted into itself copies what was there
        for (const auto insertId : insertIds)
            if (const auto insert = edit.getInsert (insertId); insert.isValid())
                sources.add (insert);
        for (const auto& copy : edit.pasteInsertTreesInto (sources, pasteTarget, arg (args, "index", -1)))
            copies.add ((int) copy[ids::id]);
        complete (object ({ { "ok", true }, { "error", juce::String() }, { "inserts", copies } }));
        return;
    }
    if (command == "soloExclusive")  { edit.soloExclusive (id); ok(); return; }
    if (command == "clearMuteSolo")  { edit.clearMuteAndSolo(); ok(); return; }
    if (command == "removeTrack") { edit.removeTrack (id); ok(); return; }
    if (command == "moveTrack")   { edit.moveTrack (id, arg (args, "index", 0)); ok(); return; }

    if (command == "setTrack") // a track or a return
    {
        auto track = edit.getChannel (id);
        if (id == daw::Edit::masterId)
            track = {};

        if (track.isValid())
        {
            if (args.hasProperty ("name"))    track.setProperty (ids::name, args["name"].toString().substring (0, 60), &undo);
            if (args.hasProperty ("colour"))  track.setProperty (ids::colour, args["colour"], &undo);
            if (args.hasProperty ("volume"))  { recordMove (id, "volume", args["volume"]); edit.setTrackVolume (id, args["volume"]); }
            if (args.hasProperty ("pan"))     { recordMove (id, "pan", args["pan"]); edit.setTrackPan (id, args["pan"]); }
            if (args.hasProperty ("mute"))    edit.setTrackMute (id, args["mute"]);
            if (args.hasProperty ("solo"))    edit.setTrackSolo (id, args["solo"]);
            if (args.hasProperty ("arm") && ! (daw::Edit::isFrozen (track) && (bool) args["arm"])) // a frozen track can't record
                edit.setTrackArm (id, args["arm"]);
            if (args.hasProperty ("monitor")) edit.setTrackMonitor (id, args["monitor"]);
            if (args.hasProperty ("monitorMode")) edit.setTrackMonitorMode (id, args["monitorMode"].toString());
            if (args.hasProperty ("input"))   // [left] mono, [left, right] stereo, [] none
            {
                const auto* list = args["input"].getArray();
                daw::Edit::Input input { daw::Edit::noInput, daw::Edit::noInput };
                if (list != nullptr && list->size() > 0) input.left = (int) list->getReference (0);
                if (list != nullptr && list->size() > 1) input.right = (int) list->getReference (1);
                edit.setTrackInput (id, input);
            }
            if (args.hasProperty ("transpose")) edit.setTrackTranspose (id, args["transpose"]);
            if (args.hasProperty ("polarity")) edit.setTrackPolarity (id, args["polarity"]);
            if (args.hasProperty ("nudge"))    edit.setTrackNudge (id, args["nudge"]);
            if (arg (args, "clearRide", false)) edit.setVolumeRide (id, {});
            if (arg (args, "clearAutomation", false)) edit.clearTrackAutomation (id);
            if (args.hasProperty ("inGain"))  edit.setChainGain (id, false, args["inGain"]);
            if (args.hasProperty ("outGain")) edit.setChainGain (id, true, args["outGain"]);
        }

        ok();
        return;
    }

    // The cue mix: on, and its voice, music and phones levels (dB).
    if (command == "setCue")
    {
        if (args.hasProperty ("on"))      edit.setCueOn (args["on"]);
        if (args.hasProperty ("voice"))   edit.setCueLevel (ids::voice, args["voice"]);
        if (args.hasProperty ("music"))   edit.setCueLevel (ids::music, args["music"]);
        if (args.hasProperty ("volume"))  edit.setCueLevel (ids::volume, args["volume"]);
        if (args.hasProperty ("inGain"))  edit.setChainGain (daw::Edit::cueId, false, args["inGain"]);
        if (args.hasProperty ("outGain")) edit.setChainGain (daw::Edit::cueId, true, args["outGain"]);
        ok();
        return;
    }

    if (command == "setMaster")
    {
        if (args.hasProperty ("volume"))  edit.setMasterVolume (args["volume"]);
        if (args.hasProperty ("pan"))     edit.setMasterPan (args["pan"]);
        if (args.hasProperty ("inGain"))  edit.setChainGain (daw::Edit::masterId, false, args["inGain"]);
        if (args.hasProperty ("outGain")) edit.setChainGain (daw::Edit::masterId, true, args["outGain"]);
        ok();
        return;
    }

    //================================================================ returns and sends
    if (command == "addReturn")
    {
        const auto effect = daw::Edit::moduleTypeFromKey (arg (args, "effect", juce::String()));
        const auto letter = juce::String::charToString ((juce::juce_wchar) ('A' + edit.getReturns().size() % 26));
        auto name = arg (args, "name", juce::String());
        if (name.trim().isEmpty())
            name = "Return " + letter;
        complete (edit.addReturn (name.substring (0, 60), effect)[ids::id]);
        return;
    }

    if (command == "groupTracks")
    {
        juce::Array<int> trackIds;
        if (const auto* list = args["tracks"].getArray())
            for (const auto& item : *list)
                trackIds.add ((int) item);

        auto name = arg (args, "name", juce::String());
        if (name.trim().isEmpty())
            name = "Group";
        const auto group = edit.groupTracks (trackIds, name.substring (0, 60));
        if (group < 0) { complete (error ("Pick at least one track to group.")); return; }
        complete (group);
        return;
    }

    if (command == "ungroup")   { edit.ungroup (id); ok(); return; }
    if (command == "setGroup")  { edit.setTrackGroup (id, arg (args, "group", -1)); ok(); return; }
    if (command == "foldGroup") { edit.setGroupFolded (id, arg (args, "folded", true)); ok(); return; }

    if (command == "removeReturn") { edit.removeReturn (id); ok(); return; }
    if (command == "moveReturn")   { edit.moveReturn (id, arg (args, "index", 0)); ok(); return; }

    if (command == "setSend")
    {
        const auto target = arg (args, "target", -1);
        if (args.hasProperty ("level")) { recordMove (id, "send:" + juce::String (target), args["level"]); edit.setSend (id, target, args["level"]); }
        if (args.hasProperty ("pre"))   edit.setSendPre (id, target, args["pre"]);
        ok();
        return;
    }

    // Automation lanes. { track, target, points: [[seconds, value]...] } replaces a lane
    // (empty: removes it); one undo step, or with `continue` part of the gesture's.
    if (command == "setLane")
    {
        std::vector<daw::Edit::AutomationPoint> points;
        if (const auto* list = args["points"].getArray())
            for (const auto& item : *list)
                if (const auto* pair = item.getArray(); pair != nullptr && pair->size() >= 2)
                    points.push_back ({ (double) pair->getReference (0), (float) (double) pair->getReference (1) });
        if (! edit.setLane (arg (args, "track", -1), arg (args, "target", juce::String()), points))
        {
            complete (error ("That lane's target isn't on this track."));
            return;
        }
        ok();
        return;
    }
    if (command == "clearLanes") { edit.clearLanes (arg (args, "track", -1)); ok(); return; }
    // { track, target }: the lane with fewer points for the same curve.
    if (command == "thinLane")
    {
        const auto trackId = arg (args, "track", -1);
        const auto target = arg (args, "target", juce::String());
        const auto track = edit.getChannel (trackId);
        const auto points = daw::Edit::getLane (track, target);
        const auto thinned = daw::Edit::thinPoints (points, daw::Edit::getThinTolerance (track, target, points));
        if (thinned.size() < points.size())
            edit.setLane (trackId, target, thinned);
        complete (object ({ { "ok", true }, { "before", (int) points.size() }, { "after", (int) thinned.size() } }));
        return;
    }
    // { mode: "off" | "touch" | "latch" }: writing automation from knob moves while playing.
    if (command == "automationMode")
    {
        automationRecorder.setMode (daw::AutomationRecorder::modeFromKey (arg (args, "mode", juce::String ("off"))));
        sessionChanged = true;
        ok();
        return;
    }
    if (command == "lanesFollowClips")
    {
        lanesFollowClips = arg (args, "on", true);
        settings.setValue ("dawLanesFollowClips", lanesFollowClips);
        sessionChanged = true;
        ok();
        return;
    }

    if (command == "setOutput") { edit.setTrackOutput (id, arg (args, "output", (int) daw::Edit::masterId)); ok(); return; }

    //================================================================ inserts
    if (command == "addInsert")
    {
        const auto type = daw::Edit::moduleTypeFromKey (args["type"].toString());
        if (! type.has_value())
        {
            complete (-1);
            return;
        }

        // `values` (optional, { valueId: number }): the settings it starts from, e.g. a preset.
        // Without them, a new effect starts from your default for that effect, if you saved one.
        std::map<juce::String, float> values;
        const auto defaults = args.hasProperty ("values") ? juce::var() : processor.getLibrary().getDefault (args["type"].toString());
        if (const auto* given = (args.hasProperty ("values") ? args["values"] : defaults).getDynamicObject())
            for (const auto& [name, value] : given->getProperties())
                if (value.isDouble() || value.isInt() || value.isInt64() || value.isBool())
                    values[name.toString()] = (float) value;

        // { rack, chain }: into that chain of a rack instead of a track's chain.
        auto insert = args.hasProperty ("rack") ? edit.addRackInsert (arg (args, "rack", -1), arg (args, "chain", 0), *type, arg (args, "index", -1))
                                                : edit.addInsert (arg (args, "track", -1), *type, arg (args, "index", -1), values);
        if (args.hasProperty ("rack") && insert.isValid())
            for (const auto& [valueId, value] : values) // part of its adding (one undo step)
                if (const juce::Identifier name (valueId); insert.hasProperty (name) && name != ids::id && name != ids::type && std::isfinite (value))
                    insert.setProperty (name, value, nullptr);

        // A new autotune starts in the song's key, when the session knows it.
        if (insert.isValid() && *type == fx::ModuleType::pitch && edit.getKey() >= 0 && ! values.count ("tuneKey"))
        {
            edit.setInsertValue (insert[ids::id], "tuneKey", (float) edit.getKey());
            edit.setInsertValue (insert[ids::id], "tuneScale", edit.isKeyMinor() ? 2.0f : 1.0f);
        }

        complete (insert[ids::id]);
        return;
    }

    if (command == "removeInsert") { edit.removeInsert (id); ok(); return; }

    // Racks: parallel chains as one insert. { ids } -> { ok, insert } (the rack, in the
    // first one's place); { id }: ungroup; { id, name? } -> { ok, chain }: a new chain;
    // { id, chain }: removes one; { id, chain, name }: renames one.
    if (command == "groupInserts")
    {
        juce::Array<int> insertIds;
        if (const auto* list = args["ids"].getArray())
            for (const auto& value : *list)
                insertIds.add ((int) value);
        const auto rack = edit.groupInserts (insertIds);
        complete (rack.isValid() ? object ({ { "ok", true }, { "insert", (int) rack[ids::id] } }) : error ("Nothing to group"));
        return;
    }
    if (command == "ungroupInsert") { edit.ungroupInsert (id); ok(); return; }
    if (command == "addRackChain")
    {
        const auto chain = edit.addRackChain (id, args["name"].toString());
        complete (chain >= 0 ? object ({ { "ok", true }, { "chain", chain } }) : error ("A rack holds up to 16 chains."));
        return;
    }
    if (command == "removeRackChain") { edit.removeRackChain (id, arg (args, "chain", -1)); ok(); return; }
    if (command == "renameRackChain") { edit.renameRackChain (id, arg (args, "chain", -1), args["name"].toString()); ok(); return; }

    // Macros. { track, index, value }: turns it (with `continue`, one undo step per gesture);
    // { track, index, insert, param, min, max }: maps a value to it (again: new range);
    // { track, index, insert, param }: unmaps; { track, index, name }: names it.
    if (command == "setMacro")   { recordMove (arg (args, "track", -1), "macro:" + juce::String (arg (args, "index", -1)), (float) (double) args["value"]); edit.setMacro (arg (args, "track", -1), arg (args, "index", -1), (float) (double) args["value"]); ok(); return; }
    if (command == "mapMacro")
    {
        if (edit.mapMacro (arg (args, "track", -1), arg (args, "index", -1), arg (args, "insert", -1), args["param"].toString(),
                           (float) (double) args["min"], (float) (double) args["max"]))
            ok();
        else
            complete (error ("That control can't follow this macro."));
        return;
    }
    if (command == "unmapMacro") { edit.unmapMacro (arg (args, "track", -1), arg (args, "index", -1), arg (args, "insert", -1), args["param"].toString()); ok(); return; }
    if (command == "nameMacro")  { edit.nameMacro (arg (args, "track", -1), arg (args, "index", -1), args["name"].toString()); ok(); return; }

    // Chains in the preset library. { track, name }: this chain saved under a name;
    // { track, default: true }: as the chain new audio tracks start with ({ track: -1,
    // default: true } clears that).
    if (command == "saveChain")
    {
        engine.captureInstrumentStates(); // plug-ins' current settings go with them
        auto& library = processor.getLibrary();
        const auto track = arg (args, "track", -1);
        const auto inserts = daw::Edit::getInserts (edit.getChannel (track));
        const auto macros = edit.getChainMacros (track); // the chain's macros go with it
        juce::String problem;
        if ((bool) args["default"])
            problem = inserts.isValid() ? library.setDefaultChain (inserts, macros) : (library.clearDefaultChain(), juce::String());
        else
            problem = inserts.isValid() ? library.saveChain (args["name"].toString(), inserts, macros) : juce::String ("There's no such track.");
        complete (problem.isEmpty() ? object ({ { "ok", true } }) : error (problem));
        return;
    }
    // { track, name, index?, factory? }: a saved chain (factory: true, one of the factory
    // vocal chains) onto a track: in place of its chain, or with `index` (-1: the end) in
    // among what's there. -> the new inserts' ids.
    if (command == "loadChain")
    {
        const auto chain = (bool) args["factory"] ? factory::makeInserts (args["name"].toString())
                                                  : processor.getLibrary().loadChain (args["name"].toString());
        const auto track = arg (args, "track", -1);
        if (! chain.isValid() || ! daw::Edit::getInserts (edit.getChannel (track)).isValid())
        {
            complete (error (! chain.isValid() ? "There's no chain called " + args["name"].toString() : juce::String ("There's no such track.")));
            return;
        }

        if (! args.hasProperty ("index"))
            for (const auto& insert : daw::Edit::getInserts (edit.getChannel (track)).createCopy())
                edit.removeInsert (insert[ids::id]);

        juce::Array<juce::ValueTree> trees;
        for (const auto& insert : chain)
            trees.add (insert);
        const auto copies = edit.pasteInsertTrees (trees, track, args.hasProperty ("index") ? arg (args, "index", -1) : -1);
        // In place of the chain, its macros come too (in among one, the track keeps its own).
        if (! args.hasProperty ("index"))
            edit.setChainMacros (track, chain.getChildWithName (ids::MACROS), copies);
        juce::Array<juce::var> newIds;
        for (const auto& copy : copies)
            newIds.add (copy[ids::id]);
        complete (object ({ { "ok", true }, { "ids", newIds } }));
        return;
    }

    // { id, index, track? }: within its chain, or (track: a track, return, group or the
    // master, 0) into another one at that index (-1: the end). It keeps running.
    if (command == "moveInsert")
    {
        // { id, rack, chain, index }: into a rack's chain.
        if (args.hasProperty ("rack"))
            complete (error (edit.moveInsertToRack (id, arg (args, "rack", -1), arg (args, "chain", 0), arg (args, "index", -1))
                                 ? juce::String() : juce::String ("Can't put that there")));
        else if (args.hasProperty ("track"))
            complete (error (edit.moveInsertTo (id, arg (args, "track", -1), arg (args, "index", -1)) ? juce::String() : juce::String ("No such effect or track")));
        else
        {
            edit.moveInsert (id, arg (args, "index", 0));
            ok();
        }
        return;
    }

    // Copies of one effect -> { ok, insert } (the copy's id). duplicateInsert puts it right
    // after; copyInsert { id, track, index } anywhere (index -1: the end).
    if (command == "duplicateInsert" || command == "copyInsert")
    {
        engine.captureInstrumentStates(); // a plug-in's current settings go into the copy
        const auto copy = command == "duplicateInsert" ? edit.duplicateInsert (id)
                                                       : edit.copyInsertTo (id, arg (args, "track", -1), arg (args, "index", -1));
        if (! copy.isValid())
            complete (error ("No such effect or track"));
        else
            complete (object ({ { "ok", true }, { "error", juce::String() }, { "insert", (int) copy[ids::id] } }));
        return;
    }

    // { id, type } or { id, plugin }: another effect (from its defaults) or plug-in in the
    // same place -> { ok, insert }.
    if (command == "replaceInsert")
    {
        juce::ValueTree replacement;
        if (args.hasProperty ("plugin"))
        {
            const auto info = processor.getPluginHost().findEffect (args["plugin"].toString());
            if (! info.has_value())
            {
                complete (error ("That plug-in isn't available. Rescan plug-ins and try again."));
                return;
            }
            replacement = edit.replaceInsertWithPlugin (id, *info);
        }
        else if (const auto type = daw::Edit::moduleTypeFromKey (args["type"].toString()))
        {
            replacement = edit.replaceInsert (id, *type);
        }

        if (! replacement.isValid())
            complete (error ("No such effect"));
        else
            complete (object ({ { "ok", true }, { "error", juce::String() }, { "insert", (int) replacement[ids::id] } }));
        return;
    }

    // { ids }: keeps copies of those effects (with a plug-in's current settings) for
    // pasteInserts { clipboard: true }, even after they're deleted (cut). Not an edit.
    if (command == "copyDevices")
    {
        engine.captureInstrumentStates();
        deviceClipboard.clear();
        if (const auto* list = args["ids"].getArray())
            for (const auto& insertId : *list)
                if (const auto insert = edit.getInsert ((int) insertId); insert.isValid())
                    deviceClipboard.add (insert.createCopy());
        complete (object ({ { "ok", true }, { "error", juce::String() }, { "count", deviceClipboard.size() } }));
        return;
    }

    if (command == "renameInsert") { edit.setInsertName (id, args["name"].toString()); ok(); return; }

    // { id, track }: a compressor, gate or dynamic EQ listens to that track (0: itself).
    if (command == "setInsertListenTo")
    {
        if (! edit.setInsertListenTo (id, (int) args["track"]))
        {
            complete (error ("That effect can't listen to another track."));
            return;
        }
        ok();
        return;
    }

    // { id, action: "switch" | "copy" }: play the other value set (the first switch makes
    // B a copy of A), or write the playing set over the other.
    if (command == "insertAB")
    {
        if (daw::Edit::isPluginInsert (edit.getInsert (id)))
        {
            complete (error ("Plug-ins keep their own A/B"));
            return;
        }
        if (args["action"].toString() == "copy")
            edit.copyInsertAB (id);
        else
            edit.switchInsertAB (id);
        ok();
        return;
    }

    if (command == "setInsert")
    {
        const auto param = args["param"].toString();
        if (const auto owner = daw::Edit::getChannelOf (edit.getInsert (id)); owner.hasType (ids::TRACK))
            recordMove (owner[ids::id], "insert:" + juce::String (id) + ":" + param, args["value"]);
        edit.setInsertValue (id, param, args["value"]);
        ok();
        return;
    }

    // { id, path? } -> { ok, file, error?, cancelled? }: the impulse response a cab or IR
    // reverb insert plays through. No path: a file chooser; path "": cleared. Loading one
    // also turns the effect's choice to "your file".
    if (command == "insertFile")
    {
        const auto insert = edit.getInsert (id);
        const auto type = insert.isValid() ? daw::Edit::moduleTypeFromKey (insert[ids::type].toString()) : std::nullopt;
        auto probe = type.has_value() ? fx::createModule (*type) : nullptr;

        if (probe == nullptr || ! probe->usesFile())
        {
            complete (error ("This effect doesn't use files."));
            return;
        }

        const auto apply = [this, id, choice = probe->getFileChoice(), check = std::shared_ptr<fx::Module> (std::move (probe))] (const juce::File& file)
        {
            if (file != juce::File())
                if (const auto problem = check->loadFile (file); problem.isNotEmpty())
                    return error (problem);

            edit.setInsertFile (id, file);
            if (file != juce::File() && choice.valueId.isNotEmpty())
                edit.setInsertValue (id, choice.valueId, choice.index);

            sessionChanged = true;
            return object ({ { "ok", true }, { "file", file.getFullPathName() } });
        };

        if (args.hasProperty ("path"))
        {
            const auto path = args["path"].toString();
            complete (apply (path.isEmpty() ? juce::File() : juce::File (path)));
            return;
        }

        const juce::File current (insert[ids::file].toString());
        withChooser ("Load an impulse response",
                     current.existsAsFile() ? current.getParentDirectory() : juce::File::getSpecialLocation (juce::File::userDocumentsDirectory),
                     fx::ImpulseFile::getWildcard(), juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                     apply, complete);
        return;
    }
    if (command == "loadPreset")   { loadPresetInto (arg (args, "track", -1), arg (args, "preset", -1)); ok(); return; }

    //================================================================ clips
    // With lanes following clips (and `lanes` not false), a clip takes its stretch of the
    // track's automation along; `copyFrom` { track, start } copies that stretch instead (a
    // Ctrl+drag copy, made as a duplicate and then a move).
    if (command == "moveClip")
    {
        const auto before = edit.getClip (id);
        const auto fromTrack = (int) trackOf (before)[ids::id];
        const auto fromStart = (double) before[ids::start], length = (double) before[ids::length];
        edit.moveClip (id, args["start"], arg (args, "track", -1));
        const auto after = edit.getClip (id);
        if (lanesFollowClips && arg (args, "lanes", true) && after.isValid() && length > 0.0)
        {
            const auto toTrack = (int) trackOf (after)[ids::id];
            if (const auto* from = args["copyFrom"].getDynamicObject())
                edit.copyLaneRange (from->getProperty ("track"), from->getProperty ("start"), (double) from->getProperty ("start") + length,
                                    toTrack, after[ids::start], false);
            else if (std::abs ((double) after[ids::start] - fromStart) > 1.0e-6 || toTrack != fromTrack)
                edit.copyLaneRange (fromTrack, fromStart, fromStart + length, toTrack, after[ids::start], true);
        }
        ok();
        return;
    }
    if (command == "trimStart")  { edit.trimClipStart (id, args["start"]); ok(); return; }
    if (command == "trimEnd")    { edit.trimClipEnd (id, args["end"]); ok(); return; }
    if (command == "split")      { complete (edit.splitClip (id, args["time"])); return; }
    if (command == "timeRange")  { complete (editTimeRange (args)); return; }
    if (command == "duplicate")
    {
        const auto copy = edit.duplicateClip (id);
        if (const auto source = edit.getClip (id), made = edit.getClip (copy); lanesFollowClips && arg (args, "lanes", true) && made.isValid())
            edit.copyLaneRange (trackOf (source)[ids::id], source[ids::start], (double) source[ids::start] + (double) source[ids::length],
                                trackOf (made)[ids::id], made[ids::start], false);
        complete (copy);
        return;
    }
    if (command == "removeClip") { edit.removeClip (id); ok(); return; }

    // A copy of a clip (from copy/cut in the UI) at a new place: { track, start, file, offset,
    // length, gain, fadeIn, fadeOut, name } -> the new clip's id, or -1.
    if (command == "pasteClip" && arg (args, "midi", false))
    {
        auto clip = edit.addMidiClip (arg (args, "track", -1), juce::jmax (0.0, (double) args["start"]), args["length"], args["name"].toString());
        if (! clip.isValid())
        {
            complete (-1);
            return;
        }

        const auto clipId = (int) clip[ids::id];
        clip.setProperty (ids::offset, juce::jmax (0.0, (double) args["offset"]), &undo);
        if (auto* notes = args["notes"].getArray())
            for (const auto& n : *notes)
                edit.addNote (clipId, n["pitch"], n["time"], n["length"], arg (n, "velocity", 100));
        if (auto* points = args["controllers"].getArray())
            for (const auto& c : *points)
                edit.addController (clipId, c["kind"].toString(), arg (c, "number", 0), arg (c, "time", 0.0), arg (c, "value", 0));
        pasteLanesWith (args, clip);
        complete (clipId);
        return;
    }

    if (command == "pasteClip")
    {
        const juce::File file (args["file"].toString());
        auto clip = edit.addClip (arg (args, "track", -1), file, juce::jmax (0.0, (double) args["start"]),
                                  args["length"], args["offset"]);
        if (! clip.isValid())
        {
            complete (-1);
            return;
        }

        if (args.hasProperty ("name"))
            clip.setProperty (ids::name, args["name"], &undo);
        edit.setClipGain ((int) clip[ids::id], arg (args, "gain", 0.0f));
        edit.setClipFades ((int) clip[ids::id], arg (args, "fadeIn", 0.0), arg (args, "fadeOut", 0.0));
        std::vector<daw::Edit::RidePoint> envelope;
        if (const auto* list = args["envelope"].getArray())
            for (const auto& item : *list)
                if (const auto* pair = item.getArray(); pair != nullptr && pair->size() >= 2)
                    envelope.push_back ({ (double) pair->getReference (0), (float) (double) pair->getReference (1) });
        edit.setClipEnvelope ((int) clip[ids::id], envelope);
        pasteLanesWith (args, clip);
        complete (clip[ids::id]);
        return;
    }
    // { id, points: [[seconds into the clip's audio, dB], ...] } (empty: removes the envelope)
    if (command == "clipEnvelope")
    {
        std::vector<daw::Edit::RidePoint> points;
        if (const auto* list = args["points"].getArray())
            for (const auto& item : *list)
                if (const auto* pair = item.getArray(); pair != nullptr && pair->size() >= 2)
                    points.push_back ({ (double) pair->getReference (0), (float) (double) pair->getReference (1) });
        edit.setClipEnvelope (id, points);
        ok();
        return;
    }
    if (command == "clipGain")   { edit.setClipGain (id, args["gain"]); ok(); return; }
    if (command == "setClip")
    {
        if (args.hasProperty ("name")) edit.setClipName (id, args["name"].toString());
        if (args.hasProperty ("mute")) edit.setClipMute (id, args["mute"]);
        if (args.hasProperty ("transpose")) edit.setClipTranspose (id, args["transpose"]);
        if (args.hasProperty ("stretch")) edit.setClipStretch (id, daw::warp::algorithmFromKey (args["stretch"].toString()));
        if (args.hasProperty ("formant")) edit.setClipFormant (id, args["formant"]);
        if (args.hasProperty ("musical") || args.hasProperty ("clipTempo"))
        {
            const auto clip = edit.getClip (id);
            auto on = args.hasProperty ("musical") ? (bool) args["musical"] : daw::Edit::isMusical (clip);
            auto bpm = arg (args, "clipTempo", 0.0);

            // Switching on with no tempo given: the clip's own tempo, found from its audio
            // the first time (or the project tempo there, when no steady beat shows).
            if (on && bpm <= 0.0 && ! clip.hasProperty (ids::clipTempo))
                if (const auto audio = engine.getAudioPool().loadNow (juce::File (clip[ids::file].toString())); audio != nullptr)
                    if (const auto found = analysis::rhythm::detectTempo (*audio, engine.getAudioPool().getSampleRate(), edit.getBeatsPerBar());
                        found.bpm > 0.0 && found.confidence >= 0.2)
                        bpm = std::round (found.bpm * 100.0) / 100.0;

            edit.setClipMusical (id, on, bpm);
        }
        if (args.hasProperty ("beatMap"))
            edit.setBeatMap (id, parseBeatMapArg (args["beatMap"]));
        ok();
        return;
    }

    // A clip's tempo definition (Edit::BeatMap). mode: steady | follow (found in its audio:
    // one tempo and a downbeat, or every beat as played), project (the take was played to
    // the project's click), half | double, bpm {bpm} (scales it), bars {bars} (the window is
    // that many bars), clear.
    if (command == "defineTempo")
    {
        const auto clip = edit.getClip (id);
        if (! clip.isValid() || daw::Edit::isMidiClip (clip))
        {
            complete (error ("Select an audio clip first."));
            return;
        }

        const auto mode = args["mode"].toString();
        const auto bar = edit.getBeatsPerBar();
        const auto free = daw::Edit::getClipWarp (clip); // file -> the straight time a definition is in
        const auto offset = (double) clip[ids::offset], length = (double) clip[ids::length];
        const auto effective = daw::Edit::getEffectiveWarp (clip);
        const auto windowFrom = free.toTarget (effective.toSource (offset)), windowTo = free.toTarget (effective.toSource (offset + length));
        daw::Edit::BeatMap map;

        if (mode == "half" || mode == "double")
            map = daw::Edit::scaleBeatMap (daw::Edit::getDefinition (clip), mode == "half" ? 0.5 : 2.0);
        else if (mode == "bpm")
            map = daw::Edit::scaleBeatMap (daw::Edit::getDefinition (clip), arg (args, "bpm", 0.0) / daw::Edit::getClipTempo (clip));
        else if (mode == "bars")
        {
            const auto beats = arg (args, "bars", 0.0) * bar;
            if (beats <= 0.0 || windowTo - windowFrom < 0.01)
            {
                complete (error ("Give the clip's length in bars."));
                return;
            }
            map = { { windowFrom, 0.0 }, { windowTo, beats } };
        }
        else if (mode == "project")
        {
            // Own beats = the project's beats where the audio plays now, from a bar line.
            const auto tempo = edit.getTempoMap();
            const auto anchor = (double) clip[ids::start] - offset;
            const auto bend = daw::Edit::getMusicalMap (clip); // identity unless musical
            const auto musical = daw::Edit::isMusical (clip);
            const auto renderedOf = [&] (double x) { return musical ? bend.toTarget (x) : x; };
            const auto straightOf = [&] (double rendered) { return musical ? bend.toSource (rendered) : rendered; };
            const auto firstBar = bar * std::ceil (tempo.toBeats (anchor + renderedOf (juce::jmin (0.0, windowFrom))) / bar - 1.0e-6);
            const auto beatOf = [&] (double x) { return tempo.toBeats (anchor + renderedOf (x)) - firstBar; };
            const auto from = juce::jmin (0.0, windowFrom), to = windowTo;
            map.push_back ({ from, beatOf (from) });
            for (auto b = std::floor (beatOf (from)) + 1.0; b < beatOf (to); b += 1.0)
                map.push_back ({ straightOf (tempo.toSeconds (b + firstBar) - anchor), b });
            map.push_back ({ to, beatOf (to) });
        }
        else if (mode == "steady" || mode == "follow")
        {
            const auto audio = engine.getAudioPool().loadNow (juce::File (clip[ids::file].toString()));
            if (audio == nullptr)
            {
                complete (error ("The clip's audio is still loading. Try again in a moment."));
                return;
            }
            const auto rate = engine.getAudioPool().getSampleRate();
            const auto found = analysis::rhythm::detectTempo (*audio, rate, bar);
            if (found.bpm <= 0.0 || found.confidence < 0.2 || found.beats.size() < 2)
            {
                complete (error ("No steady beat found in the clip. It needs a few bars of rhythm."));
                return;
            }

            const auto downbeat = (size_t) juce::jlimit (0, (int) found.beats.size() - 1, found.firstDownbeat);
            std::vector<std::pair<double, double>> beats; // file seconds, own beat
            if (mode == "steady")
            {
                const auto bpm = std::round (found.bpm * 100.0) / 100.0;
                const auto spb = 60.0 / bpm;
                const auto n = std::round ((found.beats[downbeat] - found.gridStart) / spb);
                const auto first = found.gridStart + n * spb;
                const auto fileLength = (double) audio->getNumSamples() / rate;
                if (free.isIdentity())
                    beats = { { first, 0.0 }, { first + 4.0 * spb, 4.0 } };
                else // steady in the file: every beat, through the free warp
                    for (auto b = std::floor (-first / spb); first + b * spb <= fileLength + spb; b += 1.0)
                        beats.push_back ({ first + b * spb, b });
            }
            else
            {
                for (size_t i = 0; i < found.beats.size(); ++i)
                    beats.push_back ({ found.beats[i], (double) i - (double) downbeat });
            }

            for (const auto& [seconds, beat] : beats)
                map.push_back ({ free.toTarget (seconds), beat });

            // Points on a straight line with their neighbours say nothing: thin them.
            daw::Edit::BeatMap thin;
            for (size_t i = 0; i < map.size(); ++i)
            {
                if (i > 0 && i + 1 < map.size())
                {
                    const auto& a = thin.back();
                    const auto& c = map[i + 1];
                    const auto guess = a.beat + (map[i].seconds - a.seconds) * (c.beat - a.beat) / (c.seconds - a.seconds);
                    if (std::abs (guess - map[i].beat) < 0.005)
                        continue;
                }
                thin.push_back (map[i]);
            }
            map = std::move (thin);
        }
        else if (mode != "clear")
        {
            complete (error ("Unknown tempo definition: " + mode));
            return;
        }

        if (! map.empty())
        {
            map = daw::Edit::parseBeatMap (daw::Edit::beatMapToString (map));
            const auto bpm = map.size() >= 2 ? 60.0 * (map[1].beat - map[0].beat) / (map[1].seconds - map[0].seconds) : 0.0;
            if (map.empty() || bpm < daw::Edit::minClipTempo - 1.0e-6 || bpm > daw::Edit::maxClipTempo + 1.0e-6)
            {
                complete (error ("That makes the clip " + juce::String (bpm, 1) + " BPM; a clip's tempo goes from "
                                 + juce::String (daw::Edit::minClipTempo, 0) + " to " + juce::String (daw::Edit::maxClipTempo, 0) + "."));
                return;
            }
        }

        edit.setBeatMap (id, map);
        const auto updated = edit.getClip (id);
        complete (object ({ { "ok", true }, { "clipTempo", daw::Edit::getClipTempo (updated) },
                            { "beatMap", describeBeatMap (daw::Edit::getBeatMap (updated)) } }));
        return;
    }

    // The project's tempo from a clip's tempo definition: its beats where they play now become
    // the project's beats (a drifting clip gives a drifting tempo map). A musical clip stops
    // being musical first, so it plays as it does now.
    if (command == "tempoFromClip")
    {
        const auto clip = edit.getClip (id);
        if (! clip.isValid() || daw::Edit::isMidiClip (clip) || (! clip.hasProperty (ids::beatMap) && ! clip.hasProperty (ids::clipTempo)))
        {
            complete (error ("Define the clip's tempo first (Tempo: Detect)."));
            return;
        }
        if (daw::Edit::isMusical (clip))
            edit.setClipMusical (id, false);

        const auto bar = edit.getBeatsPerBar();
        const auto definition = daw::Edit::getDefinition (clip);

        // Steady: just the tempo (the bar lines stay where they are).
        auto steady = true;
        for (size_t i = 2; i < definition.size(); ++i)
            steady = steady && std::abs ((definition[i].beat - definition[i - 1].beat) / (definition[i].seconds - definition[i - 1].seconds)
                                         - (definition[1].beat - definition[0].beat) / (definition[1].seconds - definition[0].seconds)) < 1.0e-4;
        if (steady)
        {
            edit.setTempoMap (daw::TempoMap (std::round (daw::Edit::getClipTempo (clip) * 100.0) / 100.0));
            complete (object ({ { "ok", true }, { "tempo", edit.getTempo() } }));
            return;
        }

        const auto free = daw::Edit::getClipWarp (clip);
        const auto offset = (double) clip[ids::offset], length = (double) clip[ids::length];
        const auto anchor = (double) clip[ids::start] - offset;
        // Not musical now: rendered time is straight time.
        const auto from = free.toTarget (free.toSource (offset)), to = free.toTarget (free.toSource (offset + length));
        std::vector<double> times;
        int firstDownbeat = -1;
        // From the song's start (the first segment runs on back there), so the tempo map's
        // lead-in is at most a bar, to the clip's end.
        const auto songStart = juce::jmin (from, -anchor);
        for (auto b = std::ceil (daw::Edit::beatAt (definition, songStart) - 1.0e-6); b <= daw::Edit::beatAt (definition, to) + 1.0e-6; b += 1.0)
        {
            if (firstDownbeat < 0 && std::fmod (std::fmod (b, (double) bar) + bar, (double) bar) < 1.0e-6)
                firstDownbeat = (int) times.size();
            times.push_back (anchor + daw::Edit::secondsAt (definition, b));
        }
        if (firstDownbeat < 0 || edit.setTempoMapFromBeats (times, firstDownbeat) < 0)
        {
            complete (error ("The clip needs at least two bars to set the project's tempo from."));
            return;
        }
        complete (object ({ { "ok", true }, { "tempo", edit.getTempo() } }));
        return;
    }

    if (command == "stretchClip")
    {
        edit.stretchClip (id, arg (args, "start", 0.0), arg (args, "length", 0.0));
        ok();
        return;
    }

    // Make warp permanent: renders what the clip plays (with its partners on linked tracks)
    // to new files in the project's audio folder and swaps them in. Waits for the finished
    // copy, never an interim one. One undo step; the original files stay.
    if (command == "flattenClip")
    {
        const auto clip = edit.getClip (id);
        if (! clip.isValid() || daw::Edit::isMidiClip (clip))
        {
            complete (error ("Select an audio clip first."));
            return;
        }

        struct Job { int clipId; juce::File file; daw::warp::Settings settings; };
        auto jobs = std::make_shared<std::vector<Job>>();
        auto all = daw::Edit::getLinkedClips (clip);
        all.insert (0, clip);
        for (const auto& c : all)
            if (auto settings = daw::Edit::getFlattenSettings (c); ! settings.isNeutral())
                jobs->push_back ({ (int) c[ids::id], juce::File (c[ids::file].toString()), std::move (settings) });
        if (jobs->empty())
        {
            complete (error ("Nothing to make permanent: the clip plays its file as recorded."));
            return;
        }

        auto attempt = std::make_shared<std::function<void (int)>>();
        *attempt = [this, jobs, complete, attempt, weak = std::weak_ptr<bool> (alive)] (int tries)
        {
            if (auto flag = weak.lock(); flag == nullptr || ! *flag)
                return;
            auto& pool = engine.getAudioPool();
            const auto finish = [&] (const juce::var& result) { complete (result); *attempt = nullptr; };

            auto ready = true;
            for (const auto& job : *jobs)
                if (! pool.isReady (job.file, job.settings))
                {
                    pool.get (job.file, job.settings); // starts (or keeps) its render
                    ready = false;
                }
            if (! ready)
            {
                if (tries > 3000) // five minutes
                    finish (error ("The clip's copy is still rendering. Try again in a moment."));
                else
                    juce::Timer::callAfterDelay (100, [attempt, tries] { if (*attempt) (*attempt) (tries + 1); });
                return;
            }

            const auto folder = getRecordingFolder();
            folder.createDirectory();
            std::vector<std::pair<int, juce::File>> written;
            for (const auto& job : *jobs)
            {
                const auto audio = pool.get (job.file, job.settings);
                const auto out = folder.getNonexistentChildFile (job.file.getFileNameWithoutExtension() + " flat", ".wav", false);
                const auto problem = audio == nullptr ? juce::String ("The clip's copy went missing. Try again.") : writeFloatWav (out, *audio, pool.getSampleRate());
                if (problem.isNotEmpty())
                {
                    for (const auto& [_, file] : written)
                        file.deleteFile();
                    finish (error (problem));
                    return;
                }
                written.push_back ({ job.clipId, out });
            }

            edit.getUndoManager().beginNewTransaction ("Make warp permanent");
            juce::Array<juce::var> files;
            for (const auto& [clipId, file] : written)
            {
                edit.flattenClip (clipId, file);
                files.add (file.getFullPathName());
            }
            finish (object ({ { "ok", true }, { "files", files } }));
        };
        (*attempt) (0);
        return;
    }

    // Clip commands that read the clip's audio: normalise (gain so the peak is -1 dBFS)
    // and strip silence (keep only the parts with sound, as separate clips).
    if (command == "normaliseClip" || command == "stripSilence")
    {
        const auto clip = edit.getClip (id);
        if (daw::Edit::isMidiClip (clip))
        {
            complete (error ("That works on audio clips, not MIDI clips."));
            return;
        }

        // The audio the clip plays: offset and length are measured in the rendered copy when it's warped.
        const auto audio = clip.isValid() ? engine.getAudioPool().get (juce::File (clip[ids::file].toString()), daw::Edit::getWarpSettings (clip))
                                          : nullptr;
        if (audio == nullptr)
        {
            complete (error (clip.isValid() ? "The clip's audio is still loading. Try again in a moment." : "Select a clip first."));
            return;
        }

        const auto rate = engine.getAudioPool().getSampleRate();
        const auto offset = (juce::int64) std::llround ((double) clip[ids::offset] * rate);
        const auto length = (juce::int64) std::llround ((double) clip[ids::length] * rate);

        if (command == "normaliseClip")
        {
            if (daw::cliptools::getPeak (*audio, offset, length) < 1.0e-5f)
            {
                complete (error ("The clip is silent."));
                return;
            }

            const auto gain = daw::cliptools::getNormaliseGain (*audio, offset, length, arg (args, "target", -1.0f));
            edit.setClipGain (id, gain);
            complete (object ({ { "ok", true }, { "gain", gain } }));
            return;
        }

        const auto regions = daw::cliptools::findSound (*audio, offset, length, rate, arg (args, "threshold", -45.0f));
        if (regions.empty())
        {
            complete (error ("No sound above the threshold in this clip."));
            return;
        }

        std::vector<std::pair<double, double>> parts;
        for (const auto& r : regions)
            parts.emplace_back (r.start, r.end);

        const auto created = edit.keepClipParts (id, parts);
        complete (object ({ { "ok", true }, { "clips", created.size() } }));
        return;
    }
    //================================================================ rhythm: tempo, quantize, warp
    // Selected clips (args.clips) or every clip on a track (args.track).
    const auto clipsFrom = [&] (const juce::var& a)
    {
        juce::Array<int> clips;
        if (const auto* list = a["clips"].getArray())
            for (const auto& c : *list)
                clips.add ((int) c);
        if (clips.isEmpty())
            clips = daw::rhythm::getClipIds (edit, arg (a, "track", -1));
        return clips;
    };

    // Tempo and beats of a leading track. With apply, sets the project tempo; with lineUp
    // too, slides the whole song so the track's downbeats sit on the bar lines.
    if (command == "detectTempo")
    {
        const auto track = edit.getTrack (arg (args, "track", -1));
        if (! track.isValid())
        {
            complete (error ("Pick the track that leads the tempo first."));
            return;
        }

        const auto tempo = daw::rhythm::analyseTrack (edit, engine.getAudioPool(), (int) track[ids::id]);
        if (tempo.bpm <= 0.0)
        {
            complete (error ("No steady beat found in " + track[ids::name].toString() + ". It needs a few bars of rhythm."));
            return;
        }

        const auto bpm = std::round (tempo.bpm * 100.0) / 100.0;
        auto shift = 0.0;

        if (arg (args, "apply", false))
        {
            edit.setTempoMap (daw::TempoMap (bpm)); // a steady tempo: any tempo changes go
            if (arg (args, "lineUp", false))
            {
                auto fitted = tempo;
                fitted.bpm = bpm;
                shift = daw::rhythm::getLineUpShift (edit, fitted);
                daw::rhythm::shiftSong (edit, shift);
            }
        }

        complete (object ({ { "ok", true }, { "bpm", bpm }, { "confidence", tempo.confidence },
                            { "beats", (int) tempo.beats.size() }, { "shift", shift } }));
        return;
    }

    // Quantize audio: warps the clips so their onsets land on the project grid (steps in
    // beats: 1 = quarters, 0.5 = eighths...) or on a leading track's groove (args.groove =
    // its track id). Strength, swing, catch (share of a step) and sensitivity are 0..1.
    if (command == "quantize")
    {
        const auto clips = clipsFrom (args);
        if (clips.isEmpty())
        {
            complete (error ("Select clips or a track to quantize."));
            return;
        }

        const auto steps = juce::jlimit (1.0 / 16.0, 16.0, arg (args, "steps", 0.5));
        const auto swing = juce::jlimit (0.0, 1.0, arg (args, "swing", 0.0));
        const auto songEnd = (double) engine.getLength() / engine.getSampleRate() + 10.0;
        std::vector<double> grid;

        if (const auto name = args["savedGroove"].toString(); name.isNotEmpty())
        {
            // A groove saved from a clip's hitpoints (hitpointAction groove).
            const auto grooves = daw::hitpoints::parseGrooves (edit.getState()[ids::grooves].toString());
            const auto it = std::find_if (grooves.begin(), grooves.end(), [&] (const auto& g) { return g.name == name; });
            if (it == grooves.end())
            {
                complete (error ("No saved groove called " + name));
                return;
            }
            grid = daw::hitpoints::makeGrid (*it, edit.getTempoMap(), edit.getBeatsPerBar(), 0.0, songEnd);
        }
        else if (const auto leader = edit.getTrack (arg (args, "groove", -1)); leader.isValid())
        {
            const auto tempo = daw::rhythm::analyseTrack (edit, engine.getAudioPool(), (int) leader[ids::id]);
            if (tempo.beats.size() < 4)
            {
                complete (error ("No steady beat found in " + leader[ids::name].toString() + " to quantize to."));
                return;
            }
            grid = analysis::rhythm::makeGroove (tempo.beats, steps, 0.0, songEnd, swing);
        }
        else
        {
            grid = edit.getTempoMap().makeGrid (steps, 0.0, songEnd, swing);
        }

        daw::rhythm::Options options;
        options.strength = juce::jlimit (0.0, 1.0, arg (args, "strength", 1.0));
        options.catchRange = juce::jlimit (0.0, 0.5, arg (args, "catch", 0.5));
        options.sensitivity = juce::jlimit (0.0f, 1.0f, arg (args, "sensitivity", 0.5f));
        options.iterative = arg (args, "iterative", false);
        options.safeRange = juce::jlimit (0.0, 0.5, arg (args, "safe", 0.0));
        options.maxMove = juce::jlimit (0.0, 2.0, arg (args, "maxMove", 0.0));

        const auto result = daw::rhythm::quantizeClips (edit, engine.getAudioPool(), clips, grid, options);

        // Slicing: cut at the notes and move the pieces, with no stretching.
        if (arg (args, "slice", false))
            for (auto clip : clips)
                edit.setClipStretch (clip, daw::warp::Algorithm::slice);

        complete (object ({ { "ok", true }, { "onsets", result.onsets }, { "moved", result.moved } }));
        return;
    }

    // Align to lead: line the selected clips (args.clips, or every clip of args.track) up in
    // time with the track args.guide, syllable by syllable, and with args.pitch tune their
    // notes to it. args.strength 0..1, args.maxShift seconds, args.maxStretch the ratio a
    // sung stretch may play faster or slower (see daw::voicealign). One undo step.
    // Answers { ok, aligned, unrelated, notes, match, meanShift, largestShift, message }.
    if (command == "alignVoice")
    {
        const auto clips = clipsFrom (args);
        if (clips.isEmpty())
        {
            complete (error ("Select the clips to line up, or a track."));
            return;
        }

        daw::voicealign::Options options;
        options.timing.strength = juce::jlimit (0.0, 1.0, arg (args, "strength", 1.0));
        options.timing.maxShift = juce::jlimit (0.02, 1.0, arg (args, "maxShift", 0.25));
        options.timing.maxStretch = juce::jlimit (1.05, 4.0, arg (args, "maxStretch", 1.5));
        options.timingOn = arg (args, "timing", true);
        options.matchPitch = arg (args, "pitch", false);
        if (! options.timingOn && ! options.matchPitch)
        {
            complete (error ("Choose timing, pitch or both to line up."));
            return;
        }

        const auto guide = arg (args, "guide", -1);
        const auto result = daw::voicealign::alignToGuide (edit, engine.getAudioPool(), clips, guide, options);
        if (result.error.isNotEmpty())
        {
            complete (error (result.error));
            return;
        }

        const auto ms = [] (double seconds) { return juce::String (juce::roundToInt (seconds * 1000.0)); };
        const auto clipsText = [] (int n) { return juce::String (n) + (n == 1 ? " clip" : " clips"); };
        auto message = "Lined up " + clipsText (result.aligned) + " with " + edit.getTrack (guide)[ids::name].toString();
        if (options.timingOn)
            message << ": moved " << ms (result.meanShift * options.timing.strength) << " ms on average, "
                    << ms (result.largestShift * options.timing.strength) << " ms at most";
        if (options.matchPitch)
            message << (options.timingOn ? "; " : ": ") << juce::String (result.notes) << (result.notes == 1 ? " note" : " notes") << " tuned to the lead";
        message << ".";
        if (result.unrelated > 0)
            message << " " << clipsText (result.unrelated) << (result.unrelated == 1 ? " doesn't" : " don't") << " sing the same part and stayed as they were.";

        complete (object ({ { "ok", true }, { "aligned", result.aligned }, { "unrelated", result.unrelated }, { "notes", result.notes },
                            { "match", result.match }, { "meanShift", result.meanShift }, { "largestShift", result.largestShift },
                            { "message", message } }));
        return;
    }

    // The note pitch editor's view of a clip (args.id): the take's sung notes with their
    // edits (the stored ones, or as found when nothing is edited yet), and the pitch line
    // as sung and as edited, with the loudness, every 10 ms of the clip. Times: `start`/`end`
    // and the notes' are file seconds; `at`/`until` and `times` are in the clip's rendered
    // time, as the clip editor shows it. Pitches are MIDI note numbers before transposes
    // (`transpose`: the clip's and its track's), 0 where nothing is sung.
    if (command == "pitchNotes")
    {
        const auto clip = edit.getClip (id);
        if (! clip.isValid() || daw::Edit::isMidiClip (clip))
        {
            complete (error ("Pick an audio clip to edit its notes."));
            return;
        }
        auto source = engine.getAudioPool().loadNow (juce::File (clip[ids::file].toString()));
        if (source == nullptr)
        {
            complete (error ("The clip's audio couldn't be read."));
            return;
        }

        const auto settings = daw::Edit::getWarpSettings (clip);
        const auto map = settings.map;
        const auto offset = (double) clip[ids::offset], length = (double) clip[ids::length];
        const auto linked = ! daw::Edit::getLinkedClips (clip).isEmpty();
        auto stored = daw::Edit::getClipNotes (clip);
        const auto rate = engine.getAudioPool().getSampleRate();
        const auto transpose = settings.semitones;

        juce::Thread::launch ([source, map, offset, length, linked, stored, rate, transpose, complete, weak = std::weak_ptr<bool> (alive)]
        {
            namespace pitch = analysis::pitch;
            const auto track = pitch::analyseCached (*source, rate);
            const auto notes = stored.empty() ? pitch::findNotes (*track) : stored;
            const auto shapes = pitch::getShapes (*track, notes);
            const auto from = juce::jmax (0.0, map.toSource (offset) - 0.5), to = map.toSource (offset + length) + 0.5;

            juce::DynamicObject::Ptr result (new juce::DynamicObject());
            juce::Array<juce::var> list, times, sung, edited, energy;
            for (const auto& n : notes)
                list.add (object ({ { "start", n.start }, { "end", n.end }, { "pitch", n.pitch }, { "shift", n.shift },
                                    { "straighten", n.straighten }, { "vibrato", n.vibrato }, { "formant", n.formant },
                                    { "gain", n.gain }, { "transition", n.transition },
                                    { "at", map.toTarget (n.start) }, { "until", map.toTarget (n.end) } }));
            for (int i = track->frameAt (from); i < track->size() && track->timeOf (i) <= to; i += 2)
            {
                const auto t = track->timeOf (i);
                const auto m = track->midi[(size_t) i];
                times.add (std::round (map.toTarget (t) * 1000.0) / 1000.0);
                sung.add (std::round (m * 100.0f) / 100.0f);
                edited.add (m > 0.0f ? std::round ((m + shapes[(size_t) i].semitones) * 100.0f) / 100.0f : 0.0f);
                energy.add (std::round (track->energy[(size_t) i] * 10.0f) / 10.0f);
            }

            result->setProperty ("ok", true);
            result->setProperty ("edited", ! stored.empty());
            result->setProperty ("linked", linked);
            result->setProperty ("transpose", transpose);
            result->setProperty ("notes", list);
            result->setProperty ("times", times);
            result->setProperty ("sung", sung);
            result->setProperty ("pitch", edited);
            result->setProperty ("energy", energy);
            juce::var reply (result.get());

            juce::MessageManager::callAsync ([reply, complete, weak]
            {
                if (auto flag = weak.lock(); flag != nullptr && *flag)
                    complete (reply);
            });
        });
        return;
    }

    // Stores a clip's notes with their edits (args.notes: [{ start, end, pitch, shift,
    // straighten, vibrato, formant, gain, transition }], file seconds). Nothing edited (or no
    // notes) takes the edits off.
    // The compare switch: the clip plays without its pitch changes (see getWarpSettings).
    // Not an undo step, and the page shows it while it's on.
    if (command == "setWarpBypass")
    {
        if (auto clip = edit.getClip (id); clip.isValid() && ! daw::Edit::isMidiClip (clip))
        {
            // { bypass }: pitch; { time }: timing (linked partners too, so they stay in phase).
            if (args.hasProperty ("bypass"))
                clip.setProperty (daw::ids::warpBypass, (bool) args.getProperty ("bypass", false), nullptr);
            if (args.hasProperty ("time"))
            {
                auto clips = daw::Edit::getLinkedClips (clip);
                clips.add (clip);
                for (auto c : clips)
                {
                    engine.cancelPreview ((int) c[daw::ids::id]);
                    if ((bool) args["time"])
                        c.setProperty (daw::ids::timeBypass, true, nullptr);
                    else
                        c.removeProperty (daw::ids::timeBypass, nullptr);
                }
            }
            ok();
        }
        else
            complete (error ("No such audio clip"));
        return;
    }

    // Hear a stretch of a clip ({ id, from, to } in its rendered copy's time, at most 1.5 s)
    // with note edits that aren't stored yet ({ notes }, as setPitchNotes): only the pieces
    // it touches render. Plays through the library preview. Answers at once ({ ok }).
    if (command == "auditionNote")
    {
        auto clip = edit.getClip (id);
        if (! clip.isValid() || daw::Edit::isMidiClip (clip))
        {
            complete (error ("No such audio clip"));
            return;
        }
        auto settings = daw::Edit::getWarpSettings (clip);
        if (settings.linked.size() > 1)
        {
            complete (error ("Linked tracks can't be heard one note at a time."));
            return;
        }
        if (args.hasProperty ("notes") && ! (bool) clip.getProperty (daw::ids::warpBypass, false))
            settings.notes = parsePitchNotes (args["notes"]);

        const auto gain = juce::Decibels::decibelsToGain ((float) number (clip, daw::ids::gain), -60.0f);
        auto& e = engine;
        e.getAudioPool().renderRange (juce::File (clip[daw::ids::file].toString()), settings, arg (args, "from", 0.0), arg (args, "to", 0.0),
                                      [&e, gain] (juce::AudioBuffer<float>&& audio) { e.startPreview (std::move (audio), gain); });
        ok();
        return;
    }

    // Previews while dragging (see DawEngine::setPreviewWarp): the clip plays markers
    // ({ markers }, as setWarp) or notes ({ notes }, as setPitchNotes) that aren't stored,
    // so a loop being listened to follows the hand. Not an undo step, never saved; the real
    // setWarp / setPitchNotes or cancelPreview ({ id }, or none for every clip) ends it.
    if (command == "previewWarp" || command == "previewPitchNotes")
    {
        const auto clip = edit.getClip (id);
        if (! clip.isValid() || daw::Edit::isMidiClip (clip))
        {
            complete (error ("No such audio clip"));
            return;
        }
        if (command == "previewWarp")
        {
            for (const auto& [clipId, markers] : parseWarpList (args, id))
                if (const auto other = edit.getClip (clipId); other.isValid() && ! daw::Edit::isMidiClip (other))
                    engine.setPreviewWarp (clipId, daw::warp::Map (markers));
        }
        else
        {
            if (! daw::Edit::getLinkedClips (clip).isEmpty())
            {
                complete (error ("Notes on linked tracks can't be edited one by one: unlink the track first."));
                return;
            }
            engine.setPreviewNotes (id, analysis::pitch::fromString (analysis::pitch::toString (parsePitchNotes (args["notes"]))));
        }
        ok();
        return;
    }
    if (command == "cancelPreview")
    {
        engine.cancelPreview (args.hasProperty ("id") ? id : -1);
        ok();
        return;
    }

    if (command == "setPitchNotes")
    {
        const auto clip = edit.getClip (id);
        engine.cancelPreview (id);
        if (! daw::Edit::getLinkedClips (clip).isEmpty())
        {
            complete (error ("Notes on linked tracks can't be edited one by one: unlink the track first."));
            return;
        }
        const auto notes = parsePitchNotes (args["notes"]);
        // Through the text form, which keeps every value in range.
        edit.setClipNotes (id, analysis::pitch::fromString (analysis::pitch::toString (notes)));
        ok();
        return;
    }

    // Note starts in a clip (args.id), in its rendered copy's time: [[time, strength], ...].
    // A clip's hitpoints (where its notes start): { hits: [[time, strength, state, source, peak]],
    // filter: { threshold, minLength (s), beats }, edited }. time: the clip's rendered time;
    // source: file seconds; state: "auto", "added", "locked" or "disabled" (shown grey; nothing
    // uses those). The stored filter, unless { threshold, minLength, beats } preview another
    // (not stored); a clip with nothing stored takes { sensitivity } (0..1) as the old knob did.
    // Analysed off the message thread (once per take; the filter is quick).
    if (command == "hitpoints")
    {
        const auto clip = edit.getClip (id);
        auto filter = daw::hitpoints::getFilter (clip);
        if (! daw::hitpoints::hasStored (clip) && args.hasProperty ("sensitivity"))
            filter.threshold = 1.0 - juce::jlimit (0.0, 1.0, arg (args, "sensitivity", 0.5));
        if (args.hasProperty ("threshold")) filter.threshold = juce::jlimit (0.0, 1.0, arg (args, "threshold", 0.5));
        if (args.hasProperty ("minLength")) filter.minLength = juce::jlimit (0.0, 2.0, arg (args, "minLength", 0.05));
        if (args.hasProperty ("beats"))     filter.beats = juce::jlimit (0.0, 4.0, arg (args, "beats", 0.0));

        auto find = daw::hitpoints::prepare (clip, engine.getAudioPool(), filter);
        const auto describeFilter = object ({ { "threshold", filter.threshold }, { "minLength", filter.minLength }, { "beats", filter.beats } });
        const auto edited = daw::hitpoints::hasEdits (clip);
        if (! find)
        {
            complete (object ({ { "ok", true }, { "hits", juce::Array<juce::var>() }, { "filter", describeFilter }, { "edited", edited } }));
            return;
        }
        const auto map = daw::Edit::getEffectiveWarp (clip);
        juce::Thread::launch ([find = std::move (find), map, describeFilter, edited, complete, weak = std::weak_ptr<bool> (alive)]
        {
            auto hits = std::make_shared<std::vector<daw::hitpoints::Hit>> (find());
            juce::MessageManager::callAsync ([hits, map, describeFilter, edited, complete, weak]
            {
                if (auto flag = weak.lock(); flag == nullptr || ! *flag)
                    return;
                juce::Array<juce::var> list;
                for (const auto& h : *hits)
                {
                    using daw::hitpoints::State;
                    const auto* state = h.state == State::added ? "added" : h.state == State::locked ? "locked" : h.state == State::disabled ? "disabled" : "auto";
                    list.add (juce::Array<juce::var> { map.toTarget (h.time), h.strength, state, h.time, h.peak });
                }
                complete (object ({ { "ok", true }, { "hits", list }, { "filter", describeFilter }, { "edited", edited } }));
            });
        });
        return;
    }

    // Stores a clip's hitpoints: { filter: { threshold, minLength, beats } or null (back to the
    // default), edits: [[source, "added"|"disabled"|"locked"], ...] or null (back to automatic) }.
    // Either can be left out to keep it. Undoable.
    if (command == "setHitpoints")
    {
        const auto clip = edit.getClip (id);
        if (! clip.isValid() || daw::Edit::isMidiClip (clip))
        {
            complete (error ("No such audio clip"));
            return;
        }
        auto filterText = clip[ids::hitFilter].toString();
        auto editsText = clip[ids::hitpoints].toString();
        if (args.hasProperty ("filter"))
        {
            const auto f = args["filter"];
            if (f.isObject())
            {
                daw::hitpoints::Filter filter;
                filter.threshold = juce::jlimit (0.0, 1.0, (double) f.getProperty ("threshold", 0.5));
                filter.minLength = juce::jlimit (0.0, 2.0, (double) f.getProperty ("minLength", 0.05));
                filter.beats = juce::jlimit (0.0, 4.0, (double) f.getProperty ("beats", 0.0));
                filterText = daw::hitpoints::toString (filter);
            }
            else
                filterText = {};
        }
        if (args.hasProperty ("edits"))
        {
            std::vector<daw::hitpoints::HandEdit> edits;
            if (const auto* list = args["edits"].getArray())
                for (const auto& e : *list)
                    if (e.isArray() && e.size() == 2)
                    {
                        const auto state = e[1].toString();
                        using daw::hitpoints::State;
                        edits.push_back ({ (double) e[0], state == "disabled" ? State::disabled : state == "locked" ? State::locked : State::added });
                    }
            editsText = daw::hitpoints::toString (edits);
        }
        edit.setClipHitpoints (id, filterText, editsText);
        ok();
        return;
    }

    // Uses a clip's hitpoints (the enabled ones, as shown): { id, action, ... }
    //   split               cuts the clip at each, with 5 ms fades -> { clips: [ids] }
    //   markers             a project marker at each -> { count }
    //   groove { name, bars? }  saves the groove (PROJECT grooves) -> { name, count }
    //   warp { clips? }     pins a warp tab at each where it plays now; with `clips`, every
    //                       one of them at the same timeline places -> { count }
    //   midi { pitch?, velocity? (0: from each hit's level), length? (s), track? } a MIDI note at
    //                       each, on that MIDI track or a new one under the clip's -> { track, clip, count }
    if (command == "hitpointAction")
    {
        const auto clip = edit.getClip (id);
        if (! clip.isValid() || daw::Edit::isMidiClip (clip))
        {
            complete (error ("No such audio clip"));
            return;
        }
        const auto action = args["action"].toString();
        const auto hits = daw::hitpoints::enabledTimes (daw::hitpoints::get (clip, engine.getAudioPool()));
        const auto map = daw::Edit::getEffectiveWarp (clip);
        const auto start = (double) clip[ids::start], offset = (double) clip[ids::offset], length = (double) clip[ids::length];
        std::vector<double> onTimeline; // inside the clip, not at its very edges
        for (const auto t : hits)
            if (const auto at = map.toTarget (t) - offset + start; at > start + 0.01 && at < start + length - 0.01)
                onTimeline.push_back (at);

        if (onTimeline.empty())
        {
            complete (error ("No note starts in this clip: lower the Threshold in its Hitpoints."));
            return;
        }

        if (action == "split")
        {
            juce::Array<juce::var> made { id };
            auto current = id;
            constexpr double fade = 0.005;
            for (const auto at : onTimeline)
            {
                const auto right = edit.splitClip (current, at);
                if (right < 0)
                    continue;
                const auto left = edit.getClip (current);
                edit.setClipFades (current, (double) left.getProperty (ids::fadeIn, 0.0), fade);
                edit.setClipFades (right, fade, (double) edit.getClip (right).getProperty (ids::fadeOut, 0.0));
                made.add (right);
                current = right;
            }
            complete (object ({ { "ok", true }, { "clips", made } }));
            return;
        }
        if (action == "markers")
        {
            for (const auto at : onTimeline)
                edit.addMarker (at);
            complete (object ({ { "ok", true }, { "count", (int) onTimeline.size() } }));
            return;
        }
        if (action == "groove")
        {
            auto grooves = daw::hitpoints::parseGrooves (edit.getState()[ids::grooves].toString());
            auto name = args["name"].toString().removeCharacters ("=|:").trim().substring (0, 40);
            if (name.isEmpty())
                name = clip[ids::name].toString().removeCharacters ("=|:").trim().substring (0, 30) + " groove";
            auto groove = daw::hitpoints::makeGroove (name, onTimeline, edit.getTempoMap(), edit.getBeatsPerBar(), arg (args, "bars", 1));
            grooves.erase (std::remove_if (grooves.begin(), grooves.end(), [&] (const auto& g) { return g.name == name; }), grooves.end());
            const auto count = (int) groove.offsets.size();
            grooves.push_back (std::move (groove));
            edit.getState().setProperty (ids::grooves, daw::hitpoints::toString (grooves), &edit.getUndoManager());
            complete (object ({ { "ok", true }, { "name", name }, { "count", count } }));
            return;
        }
        if (action == "warp")
        {
            juce::Array<int> targets;
            if (const auto* list = args["clips"].getArray())
                for (const auto& c : *list)
                    targets.addIfNotAlreadyThere ((int) c);
            if (targets.isEmpty())
                targets.add (id);
            int count = 0;
            for (const auto target : targets)
            {
                const auto other = edit.getClip (target);
                if (! other.isValid() || daw::Edit::isMidiClip (other))
                    continue;
                // Each clip's own map: the same timeline places, pinned where they play now.
                const auto otherMap = daw::Edit::getEffectiveWarp (other);
                const auto os = (double) other[ids::start], oo = (double) other[ids::offset], ol = (double) other[ids::length];
                auto markers = otherMap.getMarkers();
                std::vector<daw::warp::Marker> kept;
                for (const auto& m : markers)
                    if (m.target >= oo - 1.0e-6 && m.target <= oo + ol + 1.0e-6)
                        kept.push_back (m);
                if (kept.empty())
                    kept = { { otherMap.toSource (oo), oo }, { otherMap.toSource (oo + ol), oo + ol } };
                for (const auto at : onTimeline)
                {
                    const auto rendered = at - os + oo;
                    if (rendered <= oo || rendered >= oo + ol)
                        continue;
                    if (std::any_of (kept.begin(), kept.end(), [&] (const auto& m) { return std::abs (m.target - rendered) < 0.002; }))
                        continue;
                    kept.push_back ({ otherMap.toSource (rendered), rendered });
                    ++count;
                }
                engine.cancelPreview (target);
                edit.setEffectiveWarp (target, daw::warp::Map (std::move (kept)));
            }
            complete (object ({ { "ok", true }, { "count", count } }));
            return;
        }
        if (action == "midi")
        {
            auto track = edit.getTrack (arg (args, "track", -1));
            if (! track.isValid() || ! daw::Edit::isMidiTrack (track))
            {
                const auto info = processor.getPluginHost().findInstrument ("builtin:beat");
                if (! info.has_value())
                {
                    complete (error ("The drum instrument isn't available."));
                    return;
                }
                const auto owner = daw::Edit::getOwnerTrack (clip);
                track = edit.addMidiTrack ((clip[ids::name].toString() + " hits").substring (0, 60), *info, edit.getTracks().indexOf (owner) + 1);
            }
            const auto trackId = (int) track[ids::id];
            const auto midiClip = edit.addMidiClip (trackId, start, length, clip[ids::name].toString() + " hits");
            if (! midiClip.isValid())
            {
                complete (error ("Couldn't add the MIDI clip."));
                return;
            }
            const auto pitch = juce::jlimit (0, 127, arg (args, "pitch", 36));
            const auto fixed = juce::jlimit (0, 127, arg (args, "velocity", 0));
            const auto noteLength = juce::jlimit (0.01, 4.0, arg (args, "length", 0.1));
            const auto all = daw::hitpoints::get (clip, engine.getAudioPool());
            auto loudest = 1.0e-6f;
            for (const auto& h : all)
                loudest = juce::jmax (loudest, h.peak);
            int count = 0;
            for (const auto& h : all)
            {
                if (! h.isEnabled())
                    continue;
                const auto at = map.toTarget (h.time) - offset + start;
                if (at < start || at >= start + length)
                    continue;
                const auto velocity = fixed > 0 ? fixed : juce::jlimit (1, 127, (int) std::round (127.0 * std::sqrt (h.peak / loudest)));
                edit.addNote ((int) midiClip[ids::id], pitch, at - start, juce::jmin (noteLength, start + length - at), velocity);
                ++count;
            }
            complete (object ({ { "ok", true }, { "track", trackId }, { "clip", (int) midiClip[ids::id] }, { "count", count } }));
            return;
        }
        complete (error ("Unknown hitpoint action: " + action));
        return;
    }

    if (command == "sliceToKit")
    {
        // Slice a loop to the drum rack: {id (an audio clip)}. The clip is cut at
        // its hits (at most 16 slices), each slice written to the project's audio folder ("Slice
        // 3 - <clip>.wav", so the rack's rows read by number) and loaded on a pad of a new Kit
        // track. A new pattern plays the slices where they were, a block of it goes where the
        // clip is, and the clip is muted (one undo step).
        // -> {track, pattern, block, slices}
        const auto clip = edit.getClip (id);
        if (! clip.isValid() || daw::Edit::isMidiClip (clip)) { complete (error ("Pick an audio clip to slice.")); return; }
        auto& pool = engine.getAudioPool();
        // The clip's own hitpoints (its filter and hand edits, as the clip editor shows them).
        auto find = daw::hitpoints::prepare (clip, pool);
        const auto source = pool.loadNow (juce::File (clip[ids::file].toString()));
        if (! find || source == nullptr) { complete (error ("This clip's audio can't be read.")); return; }

        const auto map = daw::Edit::getEffectiveWarp (clip);
        const auto offset = (double) clip[ids::offset], length = (double) clip[ids::length];
        const auto rate = pool.getSampleRate();
        const auto folder = getRecordingFolder();
        auto base = clip[ids::name].toString().trim();
        if (base.isEmpty())
            base = juce::File (clip[ids::file].toString()).getFileNameWithoutExtension();
        base = juce::File::createLegalFileName (base).substring (0, 50);

        struct Slice { double from = 0.0, to = 0.0; juce::File file; };
        juce::Thread::launch ([this, find = std::move (find), source, map, offset, length, rate, folder, base, clipId = id, complete,
                               weak = std::weak_ptr<bool> (alive)]
        {
            std::vector<analysis::rhythm::Onset> hits;
            for (const auto& hit : find())
                if (hit.isEnabled()) // hand-placed ones are kept first
                    hits.push_back ({ map.toTarget (hit.time), hit.state == daw::hitpoints::State::automatic ? hit.strength : 2.0f });
            const auto starts = daw::loops::chooseSliceStarts (hits, offset, offset + length, micfx::inst::KitSampler::numPads);
            auto slices = std::make_shared<std::vector<Slice>>();
            juce::String problem;
            folder.createDirectory();
            for (size_t i = 0; i < starts.size(); ++i)
            {
                const auto from = starts[i], to = i + 1 < starts.size() ? starts[i + 1] : offset + length;
                const auto audio = daw::loops::cutSlice (*source, (int) std::lround (map.toSource (from) * rate),
                                                         (int) std::lround (map.toSource (to) * rate), rate);
                const auto file = folder.getNonexistentChildFile ("Slice " + juce::String ((int) i + 1) + " - " + base, ".wav", false);
                problem = CaptureRing::writeWav (file, audio, 0, audio.getNumChannels(), rate);
                if (problem.isNotEmpty())
                    break;
                slices->push_back ({ from, to, file });
            }

            juce::MessageManager::callAsync ([this, slices, problem, offset, base, clipId, complete, weak]
            {
                if (auto flag = weak.lock(); flag == nullptr || ! *flag)
                    return;
                const auto clip = edit.getClip (clipId);
                if (problem.isNotEmpty() || slices->empty() || ! clip.isValid())
                {
                    complete (error (problem.isNotEmpty() ? "The slices couldn't be written: " + problem : "The clip is gone."));
                    return;
                }
                const auto info = processor.getPluginHost().findInstrument ("builtin:kit");
                if (! info.has_value()) { complete (error ("The Kit instrument isn't available.")); return; }

                auto owner = clip.getParent();
                while (owner.isValid() && ! owner.hasType (ids::TRACK))
                    owner = owner.getParent();

                edit.getUndoManager().beginNewTransaction ("Slice to drum rack");
                const auto track = edit.addMidiTrack ((base + " slices").substring (0, 60), *info,
                                                      owner.isValid() ? edit.getTracks().indexOf (owner) + 1 : -1);
                const auto trackId = (int) track[ids::id];
                engine.rebuildNow();
                auto* instrument = dynamic_cast<micfx::inst::InstrumentProcessor*> (engine.getInstrument (trackId).get());
                auto* kit = instrument != nullptr ? micfx::inst::asKit (instrument->getEngine()) : nullptr;
                if (kit == nullptr)
                {
                    edit.getUndoManager().undo();
                    complete (error ("The Kit couldn't be set up."));
                    return;
                }

                // The slices in beats, from the clip's start (the pattern runs whole beats).
                const auto tempo = edit.getTempoMap();
                const auto clipStart = (double) clip[ids::start];
                const auto beatOf = [&] (double contentTime) { return tempo.toBeats (clipStart + contentTime - offset); };
                const auto startBeats = tempo.toBeats (clipStart);
                const auto blockBeats = juce::jmax (daw::Edit::minPatternBeats, beatOf (slices->back().to) - startBeats);
                const auto pattern = edit.addPattern (base, juce::jlimit (1.0, daw::Edit::maxPatternBeats, std::ceil (blockBeats - 1.0e-6)));
                const auto patternId = (int) pattern[ids::id];
                edit.setPatternStep (patternId, 0.25);
                edit.ensurePart (patternId, trackId);
                edit.setPartDrum (patternId, trackId, true);

                juce::Array<int> rows;
                juce::String loadProblem;
                for (int i = 0; i < (int) slices->size(); ++i)
                {
                    const auto& slice = (*slices)[(size_t) i];
                    const auto note = micfx::inst::KitSampler::noteForPad (i);
                    if (! kit->loadSample (i, slice.file, loadProblem))
                        continue;
                    rows.add (note);
                    const auto at = beatOf (slice.from) - startBeats;
                    edit.addPatternNote (patternId, trackId, note, juce::jmax (0.0, at), juce::jmax (0.25, beatOf (slice.to) - startBeats - at), 100);
                }
                edit.setPartRows (patternId, trackId, rows);
                const auto block = edit.addPatternClip (patternId, startBeats, blockBeats, edit.findFreePatternRow (startBeats, blockBeats));
                edit.setClipMute (clipId, true);
                sessionChanged = true;
                complete (object ({ { "track", trackId }, { "pattern", patternId }, { "block", block[ids::id] }, { "slices", rows.size() } }));
            });
        });
        return;
    }

    if (command == "sliceToSampler")
    {
        // Slice an audio clip to MIDI: {id (an audio clip), grid?}. The clip is cut at its hits (at
        // most 64 slices; with `grid` in beats, at that grid instead), loaded as the slices of a
        // new Sampler track (key 36 plays slice 1, 37 slice 2...), and a MIDI clip where the clip
        // is plays them back where they were. The clip is muted (one undo step).
        // -> {track, clip, slices}
        const auto clip = edit.getClip (id);
        if (! clip.isValid() || daw::Edit::isMidiClip (clip)) { complete (error ("Pick an audio clip to slice.")); return; }
        auto& pool = engine.getAudioPool();
        const auto grid = arg (args, "grid", 0.0);
        auto find = grid > 0.0 ? std::function<std::vector<daw::hitpoints::Hit>()>() : daw::hitpoints::prepare (clip, pool);
        if (grid <= 0.0 && ! find) { complete (error ("This clip's audio can't be read.")); return; }

        const auto map = daw::Edit::getEffectiveWarp (clip);
        const auto offset = (double) clip[ids::offset], length = (double) clip[ids::length];
        const auto tempo = edit.getTempoMap();
        const auto clipStart = (double) clip[ids::start];
        const auto maxSlices = micfx::inst::SamplerInstrument::maxSlices;

        juce::Thread::launch ([this, find = std::move (find), map, offset, length, tempo, clipStart, grid, maxSlices, clipId = id, complete,
                               weak = std::weak_ptr<bool> (alive)]
        {
            std::vector<double> starts; // in the clip's content time
            if (grid > 0.0)
            {
                const auto firstBeat = std::ceil (tempo.toBeats (clipStart) / grid - 1.0e-6) * grid;
                starts.push_back (offset);
                for (auto beat = firstBeat; starts.size() < (size_t) maxSlices; beat += grid)
                {
                    const auto t = tempo.toSeconds (beat) - clipStart + offset;
                    if (t >= offset + length - 0.01)
                        break;
                    if (t > offset + 0.01)
                        starts.push_back (t);
                }
            }
            else
            {
                std::vector<analysis::rhythm::Onset> hits;
                for (const auto& hit : find())
                    if (hit.isEnabled())
                        hits.push_back ({ map.toTarget (hit.time), hit.state == daw::hitpoints::State::automatic ? hit.strength : 2.0f });
                starts = daw::loops::chooseSliceStarts (hits, offset, offset + length, maxSlices);
            }

            juce::MessageManager::callAsync ([this, starts, map, offset, length, clipStart, clipId, complete, weak]
            {
                if (auto flag = weak.lock(); flag == nullptr || ! *flag)
                    return;
                const auto clip = edit.getClip (clipId);
                if (starts.empty() || ! clip.isValid())
                {
                    complete (error (clip.isValid() ? "There is nothing to slice in this clip." : "The clip is gone."));
                    return;
                }
                const auto info = processor.getPluginHost().findInstrument ("builtin:sampler");
                if (! info.has_value()) { complete (error ("The Sampler instrument isn't available.")); return; }

                auto owner = clip.getParent();
                while (owner.isValid() && ! owner.hasType (ids::TRACK))
                    owner = owner.getParent();
                auto base = clip[ids::name].toString().trim();
                if (base.isEmpty())
                    base = juce::File (clip[ids::file].toString()).getFileNameWithoutExtension();

                edit.getUndoManager().beginNewTransaction ("Slice to MIDI");
                const auto track = edit.addMidiTrack ((base + " slices").substring (0, 60), *info,
                                                      owner.isValid() ? edit.getTracks().indexOf (owner) + 1 : -1);
                const auto trackId = (int) track[ids::id];
                engine.rebuildNow();
                auto* instrument = dynamic_cast<micfx::inst::InstrumentProcessor*> (engine.getInstrument (trackId).get());
                auto* sampler = instrument != nullptr ? micfx::inst::asSampler (instrument->getEngine()) : nullptr;
                if (sampler == nullptr)
                {
                    edit.getUndoManager().undo();
                    complete (error ("The Sampler couldn't be set up."));
                    return;
                }

                // The part of the file the clip plays, and the cuts within it (file seconds).
                const auto from = juce::jmax (0.0, map.toSource (offset)), to = map.toSource (offset + length);
                juce::String problem;
                if (! sampler->load (juce::File (clip[ids::file].toString()), from, to, problem))
                {
                    edit.getUndoManager().undo();
                    complete (error (problem.isNotEmpty() ? problem : "That audio couldn't be loaded."));
                    return;
                }
                std::vector<double> inFile;
                for (const auto t : starts)
                    inFile.push_back (juce::jmax (0.0, map.toSource (t) - from));
                inFile.front() = 0.0;
                sampler->setSlices (inFile);
                for (const char* name : { "mode", "oneShot" })
                    if (auto* parameter = instrument->getState().getParameter (name))
                        parameter->setValueNotifyingHost (parameter->convertTo0to1 (1.0f));

                // The MIDI clip: a note per slice, where the slice sits in the clip.
                auto midiClip = edit.addMidiClip (trackId, clipStart, length, base);
                const auto midiId = (int) midiClip[ids::id];
                for (size_t i = 0; i < starts.size(); ++i)
                {
                    const auto at = starts[i] - offset;
                    const auto next = i + 1 < starts.size() ? starts[i + 1] - offset : length;
                    edit.addNote (midiId, micfx::inst::SamplerInstrument::firstSliceNote + (int) i, at, juce::jmax (0.02, next - at), 100);
                }
                edit.setClipMute (clipId, true);
                sessionChanged = true;
                complete (object ({ { "ok", true }, { "error", juce::String() }, { "track", trackId }, { "clip", midiId },
                                    { "slices", (int) starts.size() } }));
            });
        });
        return;
    }

    // Linked tracks warp as one (args.tracks: ids to link together); unlinkTrack takes one off.
    if (command == "linkTracks")
    {
        juce::Array<int> tracks;
        if (const auto* list = args["tracks"].getArray())
            for (const auto& t : *list)
                tracks.add ((int) t);
        if (tracks.size() < 2)
        {
            complete (error ("Pick at least two audio tracks to link."));
            return;
        }
        edit.linkTracks (tracks);
        ok();
        return;
    }
    if (command == "unlinkTrack") { edit.unlinkTrack (arg (args, "track", -1)); ok(); return; }

    // Phase: line a track up with another that recorded the same sound (args.track, args.to):
    // its polarity and nudge, as one undo step. Answers {aligned, message}.
    if (command == "alignTrack")
    {
        const auto track = edit.getTrack (arg (args, "track", -1)), to = edit.getTrack (arg (args, "to", -1));
        if (! track.isValid() || ! to.isValid() || track == to || daw::Edit::isMidiTrack (track) || daw::Edit::isMidiTrack (to))
        {
            complete (error ("Pick two audio tracks."));
            return;
        }
        const auto from = juce::jmax (analysis::getFirstAudioStart (track), analysis::getFirstAudioStart (to));
        double rateA = 0.0, rateB = 0.0;
        const auto a = analysis::readTrackAudio (to, from, 30.0, rateA);
        const auto b = analysis::readTrackAudio (track, from, 30.0, rateB);
        if (rateA <= 0.0 || ! juce::approximatelyEqual (rateA, rateB))
        {
            complete (error ("Both tracks need audio at the same sample rate to line up."));
            return;
        }

        const auto alignment = analysis::measureAlignment (a, b, rateA);
        const auto toName = to[ids::name].toString().quoted();
        if (! alignment.related)
        {
            complete (object ({ { "aligned", false },
                                { "message", "These two don't share enough of the same sound to line up (" + juce::String (juce::roundToInt (alignment.confidence * 100.0f))
                                                 + "% in common)." } }));
            return;
        }

        const auto polarity = daw::Edit::getPolarity (to) != alignment.inverted;
        const auto nudge = (float) (daw::Edit::getNudge (to) - alignment.delaySeconds * 1000.0);
        const auto id = (int) track[ids::id];
        edit.setTrackPolarity (id, polarity);
        edit.setTrackNudge (id, nudge);

        juce::String message = "Lined up with " + toName + ": ";
        message << (std::abs (nudge) < 0.005f ? juce::String ("timing as recorded")
                                              : "nudged " + juce::String (std::abs (nudge), 2) + " ms " + (nudge < 0 ? "earlier" : "later"))
                << (polarity ? ", polarity flipped" : "")
                << (alignment.sumGainDb >= 0.1f ? " (together " + juce::String (alignment.sumGainDb, 1) + " dB fuller)." : ".");
        complete (object ({ { "aligned", true }, { "message", message }, { "nudge", nudge }, { "polarity", polarity } }));
        return;
    }

    // Back to the audio as recorded (time only; transposes stay).
    if (command == "clearWarp")
    {
        for (auto clip : clipsFrom (args))
        {
            engine.cancelPreview (clip);
            edit.setClipWarp (clip, {});
        }
        ok();
        return;
    }

    // Warp markers: [[source, target], ...] in seconds (file time, rendered time). An
    // empty list clears the warp. Several clips in one undo step: { clips: [{ id, markers }] }
    // (a linked partner of a clip already in the list follows that clip, not its own entry).
    if (command == "setWarp")
    {
        juce::Array<int> done;
        for (const auto& [clipId, markers] : parseWarpList (args, id))
        {
            if (done.contains (clipId))
                continue;
            engine.cancelPreview (clipId);
            edit.setEffectiveWarp (clipId, daw::warp::Map (markers));
            done.add (clipId);
            for (const auto& partner : daw::Edit::getLinkedClips (edit.getClip (clipId)))
                done.add ((int) partner[ids::id]);
        }
        ok();
        return;
    }
    if (command == "clipFades")  { edit.setClipFades (id, args["fadeIn"], args["fadeOut"]); ok(); return; }

    //================================================================ timeline and transport
    // The tempo; with `at` (seconds), the tempo of the point in force there.
    if (command == "tempo")
    {
        if (args.hasProperty ("at"))
            edit.setTempoAt (args["at"], args["bpm"]);
        else
            edit.setTempo (args["bpm"]);
        ok();
        return;
    }

    // The whole tempo map: points [[beat, bpm, ramp], ...]; the first is the start tempo
    // (it moves to beat 0). One point (or none) makes the tempo steady.
    if (command == "tempoMap")
    {
        std::vector<daw::TempoMap::Point> points;
        if (const auto* list = args["points"].getArray())
            for (const auto& p : *list)
                if (p.isArray() && p.size() >= 2)
                    points.push_back ({ (double) p[0], (double) p[1], p.size() > 2 && (bool) p[2] });

        if (points.empty())
            points.push_back ({ 0.0, edit.getTempo(), false });

        edit.setTempoMap (daw::TempoMap (std::move (points)));
        ok();
        return;
    }
    if (command == "loop")      { edit.setLoop (args["on"], args["start"], args["end"]); ok(); return; }
    if (command == "metronome") { engine.setMetronome (args["on"]); sessionChanged = true; ok(); return; }
    if (command == "countIn")   { engine.setCountInBars (args["bars"]); sessionChanged = true; ok(); return; }
    if (command == "punch")     { engine.setPunch (args["on"]); settings.setValue ("dawPunch", engine.getPunch()); sessionChanged = true; ok(); return; }
    if (command == "preRoll")   { engine.setPreRollBars (args["bars"]); settings.setValue ("dawPreRoll", engine.getPreRollBars()); sessionChanged = true; ok(); return; }
    if (command == "clickOnlyRecording")
    {
        engine.setClickOnlyRecording (args["on"]);
        settings.setValue ("dawClickOnlyRecording", engine.getClickOnlyRecording());
        sessionChanged = true;
        ok();
        return;
    }
    if (command == "beatsPerBar") { edit.setBeatsPerBar (args["beats"]); ok(); return; }
    if (command == "metronomeVolume")
    {
        engine.setMetronomeVolume (args["volume"]);
        settings.setValue ("dawClickVolume", engine.getMetronomeVolume());
        sessionChanged = true;
        ok();
        return;
    }

    // Mix versions (Edit::addMixVersion). { action, id?, name? }: add -> { ok, id }, recall,
    // compare (recall the one before), update (store the live mix into it), rename, remove.
    if (command == "mixVersion")
    {
        const auto action = args["action"].toString();
        auto result = object ({ { "ok", true }, { "error", juce::String() } });
        if (action == "add")
            result.getDynamicObject()->setProperty ("id", edit.addMixVersion (args["name"].toString())[ids::id]);
        else if (action == "recall" || action == "compare")
        {
            const auto target = action == "compare" ? edit.getPreviousMixVersion() : id;
            if (! edit.recallMixVersion (target))
                result = error (action == "compare" ? "Make a second mix version to compare with." : "That mix version isn't there any more.");
        }
        else if (action == "update")  edit.updateMixVersion (id);
        else if (action == "rename")  edit.renameMixVersion (id, args["name"].toString());
        else if (action == "remove")  edit.removeMixVersion (id);
        else result = error ("Unknown mix version command: " + action);
        sessionChanged = true;
        complete (result);
        return;
    }

    // Arranger sections (MARKERs with a length, see Edit::rearrange). { action, id, ... }:
    //   add {start, length, kind?, name?} -> { ok, id }   range {start, length}   kind {kind}
    //   move {to: seconds}   duplicate -> { ok, id }   delete (the section's music goes too)
    if (command == "section")
    {
        const auto action = args["action"].toString();
        const auto done = [this] (bool ok, int newId, const juce::String& message)
        {
            if (ok) sessionChanged = true;
            return object ({ { "ok", ok }, { "error", ok ? juce::String() : message }, { "id", newId } });
        };
        if (action == "add")
        {
            const auto made = edit.addSection (args["start"], args["length"], args["kind"].toString(), args["name"].toString());
            complete (done (made.isValid(), made.isValid() ? (int) made[ids::id] : -1, "Mark a stretch of the song first."));
            return;
        }
        auto isSection = false;
        for (const auto& marker : edit.getSongSections())
            isSection = isSection || (int) marker[ids::id] == id;
        if (! isSection)
        {
            complete (done (false, -1, "That isn't a song section."));
            return;
        }
        if (action == "range")     { edit.setSectionRange (id, args["start"], args["length"]); complete (done (true, id, {})); return; }
        if (action == "kind")      { edit.setSectionKind (id, args["kind"].toString()); complete (done (true, id, {})); return; }
        if (action == "move")      { complete (done (edit.moveSection (id, args["to"]), id, "Drop it outside the section itself.")); return; }
        if (action == "duplicate") { const auto copy = edit.duplicateSection (id); complete (done (copy >= 0, copy, "Couldn't copy the section.")); return; }
        if (action == "delete")    { complete (done (edit.deleteSection (id), -1, "Couldn't delete the section.")); return; }
        complete (done (false, -1, "Unknown section command: " + action));
        return;
    }
    if (command == "addMarker")    { complete (edit.addMarker (args["time"], args["name"].toString())[ids::id]); return; }
    if (command == "removeMarker") { edit.removeMarker (id); ok(); return; }
    if (command == "setMarker")
    {
        if (args.hasProperty ("time")) edit.setMarkerTime (id, args["time"]);
        if (args.hasProperty ("name")) edit.setMarkerName (id, args["name"].toString());
        ok();
        return;
    }

    if (command == "transport")
    {
        const auto action = args["action"].toString();
        const auto rate = engine.getSampleRate();

        // Stop (or pause) ends a recording too and keeps the take; the playhead is locked
        // while recording, as in Cubase and Live, so a seek is ignored.
        if ((action == "pause" || action == "stop") && engine.isRecording())
            engine.stopRecording();
        else if (action == "seek" && engine.isRecording())
        {
            ok();
            return;
        }

        if (action == "play")
        {
            if (engine.getLength() > 0 && engine.getPosition() >= engine.getLength())
                engine.seek (0);
            engine.play();
        }
        else if (action == "pause") { engine.stop(); }
        else if (action == "stop")  { engine.stop(); engine.seek (0); }
        else if (action == "seek")  { engine.seek ((juce::int64) ((double) args["time"] * rate)); }

        ok();
        return;
    }

    if (command == "record")
    {
        if (arg (args, "on", false))
        {
            engine.setRecordingLatency (roundTripLatency());
            // MIDI: only the output side (keys are played to what's heard), about half.
            engine.setMidiRecordingLatency (roundTripLatency() / 2);
            complete (error (engine.startRecording (getRecordingFolder())));
        }
        else
        {
            const auto take = engine.stopRecording();
            complete (object ({ { "ok", true }, { "file", take.file.getFullPathName() }, { "dropped", take.droppedAudio } }));
        }

        return;
    }

    // "capture" { seconds? }: puts the last minutes that came into the armed tracks on them (see
    // DawEngine::capture). Answers { ok, error, seconds, tracks }.
    if (command == "capture")
    {
        engine.setRecordingLatency (roundTripLatency());
        const auto result = engine.capture (getRecordingFolder(), (double) arg (args, "seconds", 0.0));
        complete (object ({ { "ok", result.error.isEmpty() }, { "error", result.error },
                            { "seconds", result.seconds }, { "tracks", result.tracks } }));
        return;
    }

    //================================================================ files
    const auto documents = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory);
    const auto projectsFolder = project.isOpen() ? project.getFolder().getParentDirectory() : documents.getChildFile ("MicFX Projects");
    projectsFolder.createDirectory();

    using Flags = juce::FileBrowserComponent::FileChooserFlags;
    const auto saveFlags = Flags::saveMode | Flags::canSelectFiles | Flags::warnAboutOverwriting;

    if (command == "new" || command == "saveAs" || (command == "save" && ! project.isOpen()))
    {
        const auto isNew = command == "new";
        const auto name = isNew || ! project.isOpen() ? juce::String ("New Song") : project.getName();
        withChooser (isNew ? "New project" : "Save project as", projectsFolder.getChildFile (name), {},
                     Flags::saveMode | Flags::canSelectFiles,
                     [this, isNew] (const juce::File& file) { return isNew ? newProject (file) : saveProjectAs (file); },
                     complete);
        return;
    }

    // "templates": the templates to start from { builtIn: [{ source, name, description }], mine: [{ source, name }] }.
    if (command == "templates")
    {
        complete (describeTemplates());
        return;
    }

    // "newFromTemplate" { source }: asks where to put the project, then starts it from the template.
    if (command == "newFromTemplate")
    {
        const auto source = args["source"].toString();
        const auto base = source.startsWith ("user:") ? source.fromFirstOccurrenceOf ("user:", false, false)
                                                      : juce::String (daw::templates::findBuiltIn (source.fromFirstOccurrenceOf ("builtin:", false, false)) != nullptr
                                                                          ? daw::templates::findBuiltIn (source.fromFirstOccurrenceOf ("builtin:", false, false))->name
                                                                          : "New Song");
        withChooser ("New project from template", projectsFolder.getChildFile (base), {}, Flags::saveMode | Flags::canSelectFiles,
                     [this, source] (const juce::File& file) { return newFromTemplate (file, source); }, complete);
        return;
    }

    // "saveTemplate" { name }: the session without its audio, kept as one of your templates.
    if (command == "saveTemplate")
    {
        if (project.onBeforeWrite)
            project.onBeforeWrite();
        complete (error (daw::templates::saveUser (edit.getState(), args["name"].toString())));
        return;
    }

    if (command == "deleteTemplate")
    {
        complete (error (daw::templates::removeUser (args["name"].toString())));
        return;
    }

    if (command == "save")
    {
        const auto result = project.save();
        sessionChanged = true;
        complete (error (result));
        return;
    }

    if (command == "open")
    {
        // A project is a folder. Both the folder and the project.xml inside it can be picked
        // ("*.xml": macOS filters by extension only, so "project.xml" would grey it out).
        withChooser ("Open project", projectsFolder, "*.micfx;*.xml", Flags::openMode | Flags::canSelectFiles | Flags::canSelectDirectories,
                     [this] (const juce::File& picked) { return openProject (picked); },
                     complete);
        return;
    }

    if (command == "openRecent")
    {
        const juce::File folder (args["path"].toString());
        if (! daw::Project::isProjectFolder (folder))
        {
            complete (error ("That project isn't there any more."));
            return;
        }

        complete (openProject (folder));
        return;
    }

    // The start screen (ui/projects.js). "projects": the recent Live and DAW projects.
    if (command == "projects")
    {
        complete (describeProjects());
        return;
    }

    // "openAny" { path }: a recent project of either type.
    if (command == "openAny")
    {
        const juce::File file (args["path"].toString());
        if (file.hasFileExtension ("micfxlive"))
            complete (file.existsAsFile() ? openLiveProject (file) : error ("That project isn't there any more."));
        else
            complete (openProject (file));
        return;
    }

    // "browseProject" { type? }: pick a project file or folder of either type.
    if (command == "browseProject")
    {
        const auto type = args["type"].toString();
        const auto start = type == "live" ? documents.getChildFile ("MicFX Live") : projectsFolder;
        start.createDirectory();
        withChooser ("Open project", start, type == "live" ? "*.micfxlive" : type == "daw" ? "*.micfx;*.xml" : "*.micfxlive;*.micfx;*.xml",
                     (int) Flags::openMode | (int) Flags::canSelectFiles | (type == "live" ? 0 : (int) Flags::canSelectDirectories),
                     [this] (const juce::File& picked)
                     {
                         return picked.hasFileExtension ("micfxlive") ? openLiveProject (picked) : openProject (picked);
                     }, complete);
        return;
    }

    // "newLive": asks where to keep the project, then starts a fresh Live sound in it.
    if (command == "newLive")
    {
        const auto liveFolder = documents.getChildFile ("MicFX Live");
        liveFolder.createDirectory();
        withChooser ("New Live project", liveFolder.getChildFile ("New Live Song"), "*.micfxlive", Flags::saveMode | Flags::canSelectFiles,
                     [this] (const juce::File& file) { return newLiveProject (file); }, complete);
        return;
    }

    // "saveLive" / "saveLiveAs": the Live project (Save asks where when it has none yet).
    if (command == "saveLive" || command == "saveLiveAs")
    {
        if (command == "saveLive" && liveFile != juce::File())
        {
            complete (error (saveLiveProject (liveFile)));
            return;
        }

        const auto liveFolder = documents.getChildFile ("MicFX Live");
        liveFolder.createDirectory();
        withChooser ("Save Live project", liveFile != juce::File() ? liveFile : liveFolder.getChildFile ("New Live Song"), "*.micfxlive",
                     Flags::saveMode | Flags::canSelectFiles,
                     [this] (const juce::File& file) { return error (saveLiveProject (file)); }, complete);
        return;
    }

    if (command == "restore")
    {
        const auto result = project.restoreBackup (project.getRecoverableBackup());
        sessionChanged = true;
        complete (error (result));
        return;
    }

    if (command == "dismissRestore")
    {
        project.save(); // the saved version wins; the backup stays in Backups/
        sessionChanged = true;
        ok();
        return;
    }

    // "locate" { path? }: pick where missing audio went (see relinkMissing).
    if (command == "locate")
    {
        const auto path = args["path"].toString();
        const auto start = path.isNotEmpty() ? juce::File (path).getParentDirectory() : juce::File::getSpecialLocation (juce::File::userMusicDirectory);
        withChooser (path.isNotEmpty() ? "Where is " + juce::File (path).getFileName() + "?" : "Pick a folder with the missing files",
                     start.isDirectory() ? start : juce::File::getSpecialLocation (juce::File::userHomeDirectory),
                     path.isNotEmpty() ? "*" + juce::File (path).getFileExtension() : juce::String(),
                     Flags::openMode | (path.isNotEmpty() ? Flags::canSelectFiles : Flags::canSelectDirectories),
                     [this, path] (const juce::File& picked) { return relinkMissing (picked, path); }, complete);
        return;
    }

    if (command == "import")
    {
        const auto trackId = arg (args, "track", -1);
        withChooser ("Import audio", juce::File::getSpecialLocation (juce::File::userMusicDirectory), getAudioFilePatterns(),
                     Flags::openMode | Flags::canSelectFiles,
                     [this, trackId] (const juce::File& file) { return importAudio (file, trackId, -1.0, matchLoops); },
                     complete);
        return;
    }

    // "importMidi" { track?, start? }: pick a .mid file and add its parts as MIDI tracks
    // with clips. { file } skips the picker.
    if (command == "importMidi")
    {
        const auto trackId = arg (args, "track", -1);
        const auto start = arg (args, "start", -1.0);
        if (args["file"].toString().isNotEmpty())
        {
            const juce::File file (args["file"].toString());
            complete (file.existsAsFile() ? importMidi (file, trackId, start) : error ("That file isn't there any more."));
            return;
        }
        withChooser ("Import a MIDI file", juce::File::getSpecialLocation (juce::File::userMusicDirectory), "*.mid;*.midi",
                     Flags::openMode | Flags::canSelectFiles,
                     [this, trackId, start] (const juce::File& file) { return importMidi (file, trackId, start); },
                     complete);
        return;
    }

    // "exportMidi" { clip } or { track }: writes a MIDI clip, or all of a MIDI track's
    // notes, to a .mid file (asks where, unless { file } is given).
    if (command == "exportMidi")
    {
        const auto song = args.hasProperty ("clip") ? daw::midifile::fromClip (edit, arg (args, "clip", -1))
                                                    : daw::midifile::fromTrack (edit, arg (args, "track", -1));
        if (song.parts.empty())
        {
            complete (error ("There are no MIDI notes to export there."));
            return;
        }

        const auto name = juce::File::createLegalFileName (song.parts.front().name.isNotEmpty() ? song.parts.front().name : juce::String ("MIDI"));
        const auto write = [song] (const juce::File& picked)
        {
            const auto file = picked.hasFileExtension ("mid;midi") ? picked : picked.withFileExtension ("mid");
            juce::String reason;
            return daw::midifile::write (file, song, reason) ? object ({ { "ok", true }, { "error", juce::String() }, { "file", file.getFullPathName() } })
                                                             : error (reason);
        };

        if (args["file"].toString().isNotEmpty())
        {
            complete (write (juce::File (args["file"].toString())));
            return;
        }
        const auto folder = project.isOpen() ? project.getExportsFolder() : documents;
        withChooser ("Export MIDI", folder.getChildFile (name + ".mid"), "*.mid",
                     Flags::saveMode | Flags::canSelectFiles | Flags::warnAboutOverwriting, write, complete);
        return;
    }

    //================================================================ library sidebar
    if (command == "places") { complete (describePlaces()); return; }
    if (command == "browse") { complete (browseFolder (juce::File (args["path"].toString()))); return; }

    // The library's preview: { file, volume (dB) } plays up to 30 s of a file once,
    // straight to the output; { stop: true } stops it; { volume } alone changes the level.
    if (command == "preview")
    {
        const auto gain = juce::Decibels::decibelsToGain ((float) (double) args.getProperty ("volume", -6.0), -60.0f);
        if ((bool) args.getProperty ("stop", false)) { engine.stopPreview(); ok(); return; }
        if (! args.hasProperty ("file")) { engine.setPreviewGain (gain); ok(); return; }

        const juce::File file (args["file"].toString());
        juce::AudioFormatManager formats;
        formats.registerBasicFormats();
        const std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
        if (reader == nullptr || reader->sampleRate <= 0.0 || reader->lengthInSamples <= 0)
        {
            complete (error ("Couldn't play " + file.getFileName() + "."));
            return;
        }

        // In tempo (the library's "Match loops" switch): a loop is stretched to the project's
        // tempo, repeats, and starts on the next bar while the song plays.
        const auto sync = arg (args, "sync", false);
        const auto loop = sync ? daw::loops::findLoop (file, edit.getBeatsPerBar()) : std::nullopt;

        const auto maxSeconds = loop ? 130.0 : 30.0;
        const auto channels = (int) juce::jlimit (1u, 2u, reader->numChannels);
        const auto sourceLength = (int) juce::jmin (reader->lengthInSamples, (juce::int64) (maxSeconds * reader->sampleRate));
        juce::AudioBuffer<float> source (channels, sourceLength);
        reader->read (&source, 0, sourceLength, 0, true, channels > 1);

        // At the engine's rate.
        const auto ratio = reader->sampleRate / engine.getSampleRate();
        juce::AudioBuffer<float> audio;
        if (std::abs (ratio - 1.0) < 1.0e-6)
        {
            audio = std::move (source);
        }
        else
        {
            const auto length = (int) std::floor (sourceLength / ratio);
            audio.setSize (channels, juce::jmax (0, length - 4));
            for (int ch = 0; ch < channels; ++ch)
            {
                juce::LagrangeInterpolator interpolator;
                interpolator.process (ratio, source.getReadPointer (ch), audio.getWritePointer (ch), audio.getNumSamples());
            }
        }

        if (loop)
        {
            // The stretch takes a moment: off the message thread, then started at the next bar.
            const auto rate = engine.getSampleRate();
            const auto tempoMap = edit.getTempoMap();
            const auto perBar = edit.getBeatsPerBar();
            auto shared = std::make_shared<juce::AudioBuffer<float>> (std::move (audio));
            const auto bars = loop->bars;
            juce::Thread::launch ([this, shared, rate, tempoMap, perBar, bars, gain, complete, weak = std::weak_ptr<bool> (alive),
                                   from = loop->bpm]
            {
                // The loop's length at the tempo where the song is now.
                const auto sourceSeconds = shared->getNumSamples() / rate;
                const auto targetSeconds = bars * perBar * 60.0 / tempoMap.getBpmAt (0.0);
                daw::warp::Settings settings;
                settings.map = daw::warp::Map ({ { 0.0, 0.0 }, { sourceSeconds, targetSeconds } });
                settings.algorithm = daw::warp::Algorithm::drums;
                auto stretched = std::abs (targetSeconds - sourceSeconds) < 1.0e-4 ? *shared : daw::warp::render (*shared, rate, settings);
                stretched.setSize (stretched.getNumChannels(), juce::jmax (1, (int) std::lround (targetSeconds * rate)), true, true);

                juce::MessageManager::callAsync ([this, stretched = std::move (stretched), rate, tempoMap, perBar, gain, complete, weak, from,
                                                  targetSeconds]() mutable
                {
                    if (auto flag = weak.lock(); flag == nullptr || ! *flag)
                        return;
                    auto delay = 0;
                    if (engine.isPlaying())
                    {
                        const auto now = (double) engine.getPosition() / rate;
                        const auto beats = tempoMap.toBeats (now);
                        const auto nextBar = std::ceil (beats / perBar - 1.0e-6) * perBar;
                        delay = (int) std::lround ((tempoMap.toSeconds (nextBar) - now) * rate);
                    }
                    engine.startPreview (std::move (stretched), gain, true, delay);
                    complete (object ({ { "ok", true }, { "seconds", targetSeconds }, { "loop", true }, { "from", std::round (from * 10.0) / 10.0 },
                                        { "to", std::round (tempoMap.getBpmAt (0.0) * 10.0) / 10.0 } }));
                });
            });
            return;
        }

        const auto seconds = audio.getNumSamples() / engine.getSampleRate();
        engine.startPreview (std::move (audio), gain);
        complete (object ({ { "ok", true }, { "seconds", seconds }, { "cut", reader->lengthInSamples > sourceLength } }));
        return;
    }

    if (command == "matchLoops")
    {
        // The library's "Match loops to the tempo" switch, kept in the settings.
        if (args.hasProperty ("on"))
        {
            matchLoops = (bool) args["on"];
            settings.setValue ("dawMatchLoops", matchLoops);
        }
        complete (object ({ { "ok", true }, { "on", matchLoops } }));
        return;
    }

    if (command == "audioInfo")
    {
        // A file's length, and as a loop (with the switch on) its length at the project's
        // tempo: what the Draw tool paints with. -> { ok, seconds, length, loop? }
        juce::String unreadable;
        const auto file = micfx::audioimport::makeReadable (juce::File (args["file"].toString()), unreadable);
        if (unreadable.isNotEmpty()) { complete (error (unreadable)); return; }
        const auto seconds = readAudioLength (file);
        if (const auto* message = std::get_if<juce::String> (&seconds)) { complete (error (*message)); return; }
        auto reply = object ({ { "ok", true }, { "error", juce::String() }, { "seconds", std::get<double> (seconds) }, { "length", std::get<double> (seconds) } });
        if (arg (args, "match", matchLoops))
            if (const auto loop = daw::loops::findLoop (file, edit.getBeatsPerBar()))
            {
                const auto tempo = edit.getTempoMap();
                const auto at = juce::jmax (0.0, arg (args, "start", 0.0));
                const auto beats = tempo.toBeats (at);
                reply.getDynamicObject()->setProperty ("length", tempo.toSeconds (beats + loop->bars * edit.getBeatsPerBar()) - at);
                reply.getDynamicObject()->setProperty ("loop", object ({ { "bars", loop->bars }, { "from", std::round (loop->bpm * 10.0) / 10.0 } }));
            }
        complete (reply);
        return;
    }

    if (command == "importFile")
    {
        const juce::File file (args["file"].toString());
        if (isMidiFile (file) && file.existsAsFile())
        {
            complete (importMidi (file, arg (args, "track", -1), arg (args, "start", -1.0)));
            return;
        }
        complete (juce::File::isAbsolutePath (args["file"].toString()) && file.existsAsFile()
                      ? importAudio (file, arg (args, "track", -1), arg (args, "start", -1.0), arg (args, "match", matchLoops),
                                    arg (args, "continue", false))
                      : error ("That file isn't there any more."));
        return;
    }

    if (command == "addPlace")
    {
        withChooser ("Add a folder to the library", juce::File::getSpecialLocation (juce::File::userMusicDirectory), {},
                     Flags::openMode | Flags::canSelectDirectories,
                     [this] (const juce::File& folder)
                     {
                         if (! folder.isDirectory())
                             return error (folder.getFileName() + " isn't a folder.");
                         auto places = juce::StringArray::fromLines (settings.getValue ("dawBrowserPlaces"));
                         places.removeEmptyStrings();
                         places.addIfNotAlreadyThere (folder.getFullPathName());
                         settings.setValue ("dawBrowserPlaces", places.joinIntoString ("\n"));
                         auto result = describePlaces();
                         result.getDynamicObject()->setProperty ("added", folder.getFullPathName());
                         return result;
                     },
                     complete);
        return;
    }

    if (command == "removePlace")
    {
        auto places = juce::StringArray::fromLines (settings.getValue ("dawBrowserPlaces"));
        places.removeString (args["path"].toString());
        places.removeEmptyStrings();
        settings.setValue ("dawBrowserPlaces", places.joinIntoString ("\n"));
        complete (describePlaces());
        return;
    }

    if (command == "exportSetup")
    {
        // What the Export panel starts from: the last choices, and where files go by default.
        const auto exports = project.isOpen() ? project.getExportsFolder() : documents;
        auto saved = juce::JSON::parse (settings.getValue ("dawExportOptions"));
        if (! saved.getDynamicObject())
            saved = new juce::DynamicObject();

        const auto folder = juce::File (saved["folder"].toString());
        saved.getDynamicObject()->setProperty ("folder", folder.isDirectory() ? folder.getFullPathName() : exports.getFullPathName());
        if (saved["name"].toString().isEmpty())
            saved.getDynamicObject()->setProperty ("name", project.isOpen() ? project.getName() : juce::String ("Mix"));

        auto qualities = new juce::DynamicObject();
        for (const char* format : { "ogg", "mp3" })
        {
            juce::Array<juce::var> names;
            for (const auto& q : daw::Exporter::qualityNames (format))
                names.add (q);
            qualities->setProperty (format, names);
        }

        complete (object ({ { "ok", true }, { "options", saved }, { "qualities", juce::var (qualities) },
                            { "sampleRate", engine.getSampleRate() }, { "defaultName", project.isOpen() ? project.getName() : juce::String ("Mix") } }));
        return;
    }

    if (command == "pickExportFolder")
    {
        withChooser ("Export to which folder?", juce::File (args["folder"].toString()), {},
                     Flags::openMode | Flags::canSelectDirectories,
                     [] (const juce::File& folder)
                     {
                         return folder.isDirectory() ? object ({ { "ok", true }, { "folder", folder.getFullPathName() } })
                                                     : error (folder.getFileName() + " isn't a folder.");
                     },
                     complete);
        return;
    }

    // "freeze" { id }: renders the whole track alone (through its effects and instrument, not
    // its fader, pan or sends) and plays that instead of them, which saves their CPU; its
    // own parts stay as they were. "unfreeze" { id } puts them back. Progress and the end
    // come as "dawBounce" events with freeze: true.
    if (command == "freeze")
    {
        if (bounceJob != nullptr)                 { complete (error ("A track is already rendering.")); return; }
        const auto track = edit.getTrack (id);
        if (! track.isValid())                    { complete (error ("Select a track to freeze.")); return; }
        if (daw::Edit::isFrozen (track))          { complete (error ("That track is already frozen.")); return; }

        engine.captureInstrumentStates();
        daw::Exporter::Settings settings;
        settings.sampleRate = engine.getSampleRate();
        settings.bitDepth = 32;
        settings.start = 0.0;
        settings.tail = 2.0;

        const auto file = getRecordingFolder().getNonexistentChildFile (juce::File::createLegalFileName (track[ids::name].toString() + " (frozen)"), ".wav", false);
        auto exporter = std::make_shared<daw::Exporter> (edit, settings); // snapshot on this thread
        auto job = std::make_shared<ExportJob>();
        bounceJob = job;
        bounceTrack = id;
        bounceStart = 0.0;
        bounceIsFreeze = true;

        juce::Thread::launch ([exporter, job, file, trackId = id]
        {
            job->result = exporter->exportTrack (trackId, file, [job] (double p) { job->progress = p; return ! job->cancel.load(); }, true);
            job->finished = true;
        });
        ok();
        return;
    }

    if (command == "unfreeze")
    {
        if (! daw::Edit::isFrozen (edit.getTrack (id))) { complete (error ("That track isn't frozen.")); return; }
        edit.getUndoManager().beginNewTransaction ("Unfreeze track");
        edit.unfreezeTrack (id);
        edit.getUndoManager().beginNewTransaction();
        sessionChanged = true;
        ok();
        return;
    }

    // "bounce" { track, start?, end? }: renders the track alone (through its effects) to a
    // new audio track under it and mutes it; progress and the end come as "dawBounce"
    // events. "bounce" { cancel: true } stops it.
    if (command == "bounce")
    {
        if (arg (args, "cancel", false))
        {
            if (bounceJob != nullptr)
                bounceJob->cancel = true;
            ok();
            return;
        }
        if (bounceJob != nullptr)                 { complete (error ("A track is already bouncing.")); return; }
        if (! edit.getTrack (id).isValid())       { complete (error ("Select a track to bounce.")); return; }

        engine.captureInstrumentStates();
        daw::Exporter::Settings settings;
        settings.sampleRate = engine.getSampleRate();
        settings.bitDepth = 32;
        settings.start = juce::jmax (0.0, (double) arg (args, "start", 0.0));
        settings.end = arg (args, "end", -1.0);
        settings.tail = settings.end >= 0.0 ? 0.0 : 2.0;

        const auto name = edit.getTrack (id)[ids::name].toString();
        const auto file = getRecordingFolder().getNonexistentChildFile (juce::File::createLegalFileName (name + " (bounced)"), ".wav", false);
        auto exporter = std::make_shared<daw::Exporter> (edit, settings); // snapshot on this thread
        auto job = std::make_shared<ExportJob>();
        bounceJob = job;
        bounceTrack = id;
        bounceStart = settings.start;
        bounceIsFreeze = false;

        juce::Thread::launch ([exporter, job, file, trackId = id]
        {
            job->result = exporter->exportTrack (trackId, file, [job] (double p) { job->progress = p; return ! job->cancel.load(); });
            job->finished = true;
        });
        ok();
        return;
    }

    if (command == "export")
    {
        if (exportJob != nullptr)
        {
            complete (error ("An export is already running."));
            return;
        }

        const auto stems = args["kind"].toString() == "stems";
        const auto format = daw::Exporter::formatExtension (args["format"].toString());
        const juce::File folder (args["folder"].toString());
        auto name = juce::File::createLegalFileName (args["name"].toString().trim());
        if (name.isEmpty())
            name = project.isOpen() ? project.getName() : juce::String ("Mix");
        if (stems)
            name += " stems";

        if (folder == juce::File() || (! folder.isDirectory() && ! folder.createDirectory().wasOk()))
        {
            complete (error ("Pick a folder to export to."));
            return;
        }

        const auto destination = stems ? folder.getChildFile (name) : folder.getChildFile (name + "." + format);

        // Replacing a file or a stems folder with files in it needs a second click.
        if (! (bool) arg (args, "overwrite", false)
            && (stems ? destination.getNumberOfChildFiles (juce::File::findFiles, "*." + format) > 0 : destination.existsAsFile()))
        {
            complete (object ({ { "ok", false }, { "exists", true }, { "error", destination.getFileName() + " already exists." } }));
            return;
        }

        auto saved = new juce::DynamicObject();
        for (const char* key : { "kind", "format", "bitDepth", "quality", "sampleRate", "tail", "normalise", "name" })
            saved->setProperty (key, args[key]);
        saved->setProperty ("folder", folder.getFullPathName());
        settings.setValue ("dawExportOptions", juce::JSON::toString (juce::var (saved), true));

        startExport (args, destination);
        complete (error ({}));
        return;
    }

    if (command == "takes")
    {
        complete (handleTakes (args));
        return;
    }

    if (command == "toMidi")
    {
        complete (handleToMidi (args));
        return;
    }

    if (command == "songMap")
    {
        complete (handleSongMap (args));
        return;
    }

    if (command == "backingVocals")
    {
        complete (handleBackingVocals (args));
        return;
    }

    if (command == "key")
    {
        complete (handleKey (args));
        return;
    }

    if (command == "chords")
    {
        complete (handleChords (args));
        return;
    }

    if (command == "guide")
    {
        // "fromMidi" { file?, start? }: the melody of a .mid file (asks which, unless { file } is given).
        if (args["action"].toString() == "fromMidi")
        {
            const auto start = arg (args, "start", -1.0);
            if (args["file"].toString().isNotEmpty())
            {
                const juce::File file (args["file"].toString());
                complete (file.existsAsFile() ? guideFromMidi (file, start) : error ("That file isn't there any more."));
                return;
            }
            withChooser ("Choose a MIDI file with the melody", juce::File::getSpecialLocation (juce::File::userMusicDirectory), "*.mid;*.midi",
                         Flags::openMode | Flags::canSelectFiles,
                         [this, start] (const juce::File& file) { return guideFromMidi (file, start); }, complete);
            return;
        }
        complete (handleGuide (args));
        return;
    }

    if (command == "fitChain")
    {
        complete (handleFit (args));
        return;
    }

    if (command == "autoMix")
    {
        if (auto result = handleAutoMix (args, complete); ! result.isVoid())
            complete (result);
        return;
    }

    if (command == "mixCheck")
    {
        if (auto result = handleMixCheck (args, complete); ! result.isVoid())
            complete (result);
        return;
    }

    if (command == "stems")
    {
        complete (handleStems (args));
        return;
    }

    if (command == "rebalance")
    {
        complete (handleRebalance (args));
        return;
    }

    if (command == "cancelExport")
    {
        if (exportJob != nullptr)
            exportJob->cancel = true;
        ok();
        return;
    }

    if (command == "reveal")
    {
        const juce::File file (args["path"].toString());
        if (file.exists())
            file.revealToUser();
        else if (project.isOpen())
            project.getFolder().revealToUser();
        ok();
        return;
    }

    complete (error ("Unknown command: " + command));
}

//==============================================================================
// MIDI tracks, notes and instruments.
juce::var DawBridge::describeInstruments() const
{
    auto& host = processor.getPluginHost();
    juce::Array<juce::var> list;

    for (const auto& info : host.getInstruments())
        list.add (object ({ { "id", info.id }, { "name", info.name }, { "kind", instrumentKind (info.format) },
                            { "vendor", info.vendor }, { "format", info.format } }));

    juce::Array<juce::var> effects;
    for (const auto& info : host.getEffects())
        effects.add (object ({ { "id", info.id }, { "name", info.name }, { "kind", instrumentKind (info.format) },
                               { "vendor", info.vendor }, { "format", info.format } }));

    return object ({ { "ok", true }, { "instruments", list }, { "effects", effects }, { "scanning", host.isScanning() },
                     { "folders", host.getExtraFolders() } });
}

juce::var DawBridge::addPluginInsert (int trackId, const juce::String& pluginId, int index)
{
    const auto info = processor.getPluginHost().findEffect (pluginId);
    if (! info.has_value())
        return error ("That plug-in isn't available. Rescan plug-ins and try again.");

    const auto insert = edit.addPluginInsert (trackId, *info, index);
    if (! insert.isValid())
        return error ("Pick a track first.");

    return object ({ { "ok", true }, { "error", juce::String() }, { "insert", (int) insert[ids::id] } });
}

void DawBridge::showPluginWindow (int insertId)
{
    if (const auto it = pluginWindows.find (insertId); it != pluginWindows.end())
    {
        it->second->toFront (true);
        return;
    }

    const auto plugin = engine.getInsertPlugin (insertId);
    if (plugin == nullptr)
        return;

    const auto owner = daw::Edit::getChannelOf (edit.getInsert (insertId));
    const auto ownerName = owner.hasType (ids::MASTER) ? juce::String ("Master") : owner[ids::name].toString();
    pluginWindows[insertId] = std::make_unique<InstrumentWindow> (ownerName + " - " + plugin->getName(), plugin, [this, insertId]
    {
        pluginWindows.erase (insertId);
        sessionChanged = true;
    });
    sessionChanged = true;
}

juce::var DawBridge::addInstrument (int trackId, const juce::String& instrumentId)
{
    const auto info = processor.getPluginHost().findInstrument (instrumentId);
    if (! info.has_value())
        return error ("That instrument isn't available. Rescan plug-ins and try again.");

    auto track = edit.getTrack (trackId);
    const auto hasAudioClips = [&]
    {
        for (const auto& child : track)
            if (child.hasType (ids::CLIP) && ! daw::Edit::isMidiClip (child))
                return true;
        return false;
    };

    // On a MIDI track (or an empty audio track): swap its instrument. Otherwise a new MIDI
    // track, right below the one it was dropped on.
    if (track.isValid() && (daw::Edit::isMidiTrack (track) || ! hasAudioClips()))
    {
        edit.setInstrument (trackId, *info);
        if (track[ids::arm])
            edit.setTrackArm (trackId, true); // re-applies monitoring for the new kind
    }
    else
    {
        const auto index = track.isValid() ? edit.getTracks().indexOf (track) + 1 : -1;
        trackId = (int) edit.addMidiTrack (info->name.substring (0, 60), *info, index)[ids::id];
    }

    return object ({ { "ok", true }, { "error", juce::String() }, { "track", trackId } });
}

void DawBridge::showInstrumentWindow (int trackId)
{
    if (const auto it = instrumentWindows.find (trackId); it != instrumentWindows.end())
    {
        it->second->toFront (true);
        return;
    }

    const auto instrument = engine.getInstrument (trackId);
    if (instrument == nullptr)
        return;

    const auto title = edit.getTrack (trackId)[ids::name].toString() + " - " + instrument->getName();
    instrumentWindows[trackId] = std::make_unique<InstrumentWindow> (title, instrument, [this, trackId]
    {
        instrumentWindows.erase (trackId);
        sessionChanged = true;
    });
    sessionChanged = true;
}

// The MIDI commands:
//   instruments                      -> { ok, instruments: [{ id, name, kind, vendor, format }], scanning, folders }
//   addInstrument {track, instrument} on a MIDI track (or empty audio track) swaps its
//                                    instrument; track -1 (or one with audio) adds a MIDI track
//                                    -> { ok, track }
//   addMidiTrack {name, instrument}  -> the new track's id
//   scanPlugins {full}               look for instrument plugins ("dawPlugins" reports)
//   addPluginFolder / removePluginFolder {path}   extra folders to scan
//   showInstrument {track}           opens the plugin's own window
//   addPluginInsert {track, plugin, index}  an effect plugin (an id from "instruments"'
//                                    `effects`) into a track's (0: the master's) chain at
//                                    index (-1: the end) -> { ok, insert }
//   showPluginInsert {id}            opens an effect plugin insert's own window
//   pluginParameters {id}            its parameters -> [{ index, name, text, value (0..1) }]
//   setPluginPanel {id, add | remove: index}  a parameter shown as a knob on its card (the
//                                    insert value p<index>), or taken off -> { ok, param }
//   addMidiClip {track, start, length} -> the new clip's id
//   editNotes {clip, add: [{pitch, time, length, velocity}], change: [{id, ...}], remove: [ids]}
//                                    one undo step -> { ok, added: [ids] }
//   editControllers {clip, add: [{kind: "cc" | "bend" | "pressure", number, time, value}],
//                    change: [{id, time, value}], remove: [ids]}
//                                    CC (0..127), pitch bend (-8192..8191) and channel pressure
//                                    points of a MIDI clip, one undo step -> { ok, added: [ids] }
//   liveNote {note, velocity}        plays a note on the armed/monitored MIDI tracks (0 = off)
bool DawBridge::handleMidi (const juce::String& command, const juce::var& args, Complete& complete)
{
    auto& host = processor.getPluginHost();

    if (command == "instruments")
    {
        complete (describeInstruments());
        return true;
    }

    if (command == "addInstrument")
    {
        complete (addInstrument (arg (args, "track", -1), args["instrument"].toString()));
        return true;
    }

    if (command == "addMidiTrack")
    {
        auto info = host.findInstrument (args["instrument"].toString()).value_or (daw::instruments::getDefault());
        const auto name = args["name"].toString().isNotEmpty() ? args["name"].toString()
                                                               : "MIDI " + juce::String (edit.getTracks().size() + 1);
        complete (edit.addMidiTrack (name.substring (0, 60), info, arg (args, "index", -1))[ids::id]);
        return true;
    }

    if (command == "scanPlugins")
    {
        host.startScan (arg (args, "full", false));
        emit ("dawPlugins", object ({ { "scanning", true }, { "progress", 0.0 } }));
        complete (error ({}));
        return true;
    }

    if (command == "addPluginFolder")
    {
        using Flags = juce::FileBrowserComponent::FileChooserFlags;
        withChooser ("Add a plug-in folder", juce::File::getSpecialLocation (juce::File::userHomeDirectory), {},
                     Flags::openMode | Flags::canSelectDirectories,
                     [this] (const juce::File& folder)
                     {
                         auto& h = processor.getPluginHost();
                         auto folders = h.getExtraFolders();
                         folders.addIfNotAlreadyThere (folder.getFullPathName());
                         h.setExtraFolders (folders);
                         h.startScan();
                         emit ("dawPlugins", object ({ { "scanning", true }, { "progress", 0.0 } }));
                         return error ({});
                     },
                     complete);
        return true;
    }

    if (command == "removePluginFolder")
    {
        auto folders = host.getExtraFolders();
        folders.removeString (args["path"].toString());
        host.setExtraFolders (folders);
        complete (error ({}));
        return true;
    }

    if (command == "addPluginInsert")
    {
        complete (addPluginInsert (arg (args, "track", -1), args["plugin"].toString(), arg (args, "index", -1)));
        return true;
    }

    if (command == "pluginParameters")
    {
        complete (describePluginParameters (arg (args, "id", -1)));
        return true;
    }

    if (command == "setPluginPanel")
    {
        const auto insertId = arg (args, "id", -1);
        if (args.hasProperty ("remove"))
        {
            complete (edit.removePluginPanel (insertId, arg (args, "remove", -1)) ? error ({}) : error ("That knob isn't on the card."));
            return true;
        }
        const auto index = arg (args, "add", -1);
        const auto plugin = engine.getInsertPlugin (insertId);
        if (plugin == nullptr || ! juce::isPositiveAndBelow (index, plugin->getParameters().size()))
        {
            complete (error ("The plug-in isn't running, or has no such parameter."));
            return true;
        }
        if (daw::PluginInsert::getPanel (edit.getInsert (insertId)).size() >= daw::Edit::maxPanelParameters)
        {
            complete (error ("A card shows up to " + juce::String (daw::Edit::maxPanelParameters) + " of its parameters."));
            return true;
        }
        complete (edit.addPluginPanel (insertId, index, plugin->getParameters()[index]->getValue())
                      ? object ({ { "ok", true }, { "param", daw::PluginInsert::panelValueId (index) } })
                      : error ("That parameter is on the card already."));
        return true;
    }

    if (command == "showPluginInsert")
    {
        const auto insertId = arg (args, "id", -1);
        if (engine.getInsertPlugin (insertId) == nullptr)
        {
            const auto reason = engine.getInsertPluginError (insertId);
            complete (error (reason.isNotEmpty() ? reason : juce::String ("The plug-in is still loading.")));
            return true;
        }

        showPluginWindow (insertId);
        complete (error ({}));
        return true;
    }

    if (command == "showInstrument")
    {
        const auto trackId = arg (args, "track", -1);
        if (engine.getInstrument (trackId) == nullptr)
        {
            const auto reason = engine.getInstrumentError (trackId);
            complete (error (reason.isNotEmpty() ? reason : juce::String ("The instrument is still loading.")));
            return true;
        }

        showInstrumentWindow (trackId);
        complete (error ({}));
        return true;
    }

    if (command == "addMidiClip")
    {
        const auto trackId = arg (args, "track", -1);
        const auto start = arg (args, "start", 0.0);
        const auto tempo = edit.getTempoMap();
        const auto bar = tempo.toSeconds (tempo.toBeats (start) + edit.getBeatsPerBar()) - start; // one bar from there
        const auto clip = edit.addMidiClip (trackId, start, arg (args, "length", bar));
        complete (clip.isValid() ? clip[ids::id] : juce::var (-1));
        return true;
    }

    if (command == "editNotes")
    {
        const auto clipId = arg (args, "clip", -1);
        if (! daw::Edit::isMidiClip (edit.getClip (clipId)))
        {
            complete (error ("Pick a MIDI clip first."));
            return true;
        }

        if (auto* removed = args["remove"].getArray())
            for (const auto& id : *removed)
                edit.removeNote (id);

        if (auto* changed = args["change"].getArray())
        {
            for (const auto& n : *changed)
            {
                const auto note = edit.getNote (n["id"]);
                if (! note.isValid())
                    continue;

                edit.setNote (n["id"], arg (n, "pitch", (int) number (note, ids::pitch)), arg (n, "time", number (note, ids::time)),
                              arg (n, "length", number (note, ids::length)), arg (n, "velocity", (int) number (note, ids::velocity)));
            }
        }

        juce::Array<juce::var> added;
        if (auto* notes = args["add"].getArray())
            for (const auto& n : *notes)
                added.add (edit.addNote (clipId, n["pitch"], n["time"], n["length"], arg (n, "velocity", 100))[ids::id]);

        complete (object ({ { "ok", true }, { "error", juce::String() }, { "added", added } }));
        return true;
    }

    if (command == "editControllers")
    {
        const auto clipId = arg (args, "clip", -1);
        if (! daw::Edit::isMidiClip (edit.getClip (clipId)))
        {
            complete (error ("Pick a MIDI clip first."));
            return true;
        }

        if (auto* removed = args["remove"].getArray())
            for (const auto& id : *removed)
                edit.removeController (id);

        if (auto* changed = args["change"].getArray())
        {
            for (const auto& c : *changed)
            {
                const auto point = edit.getController (c["id"]);
                if (point.isValid())
                    edit.setController (c["id"], arg (c, "time", number (point, ids::time)), arg (c, "value", (int) number (point, ids::value)));
            }
        }

        juce::Array<juce::var> added;
        if (auto* points = args["add"].getArray())
            for (const auto& c : *points)
            {
                const auto point = edit.addController (clipId, c["kind"].toString(), arg (c, "number", 0), arg (c, "time", 0.0), arg (c, "value", 0));
                if (point.isValid())
                    added.add (point[ids::id]);
            }

        complete (object ({ { "ok", true }, { "error", juce::String() }, { "added", added } }));
        return true;
    }

    // MIDI effects (arp, chord, scale) on a MIDI track, before its instrument.
    if (command == "addMidiFx")
    {
        const auto fx = edit.addMidiFx (arg (args, "track", -1), args["type"].toString(), arg (args, "index", -1));
        if (! fx.isValid())
            complete (error ("MIDI effects go on MIDI tracks (up to 8 each)."));
        else
            complete (object ({ { "ok", true }, { "error", juce::String() }, { "id", (int) fx[ids::id] } }));
        return true;
    }

    if (command == "setMidiFx")
    {
        const auto id = arg (args, "id", -1);
        if (! edit.getMidiFx (id).isValid()) { complete (error ("That MIDI effect is gone.")); return true; }
        if (auto* object = args.getDynamicObject())
            for (const auto& property : object->getProperties())
                if (property.name != juce::Identifier ("id") && property.name != juce::Identifier ("continue"))
                    edit.setMidiFx (id, property.name.toString(), property.value);
        complete (error ({}));
        return true;
    }

    if (command == "removeMidiFx") { edit.removeMidiFx (arg (args, "id", -1)); complete (error ({})); return true; }
    if (command == "moveMidiFx")   { edit.moveMidiFx (arg (args, "id", -1), arg (args, "index", 0)); complete (error ({})); return true; }

    if (command == "kitSample")
    {
        // Loads an audio file onto a pad of the track's Kit (file empty: clears the pad). `note`
        // is the pad's key (36-51); the rack then names that row after the sample.
        auto* instrument = dynamic_cast<micfx::inst::InstrumentProcessor*> (engine.getInstrument (arg (args, "track", -1)).get());
        auto* kit = instrument != nullptr ? micfx::inst::asKit (instrument->getEngine()) : nullptr;
        if (kit == nullptr) { complete (error ("This track's instrument isn't a Kit.")); return true; }

        const auto pad = micfx::inst::KitSampler::padForNote (arg (args, "note", 36));
        if (! micfx::inst::KitSampler::isPad (pad)) { complete (error ("The Kit's pads are the notes 36 to 51.")); return true; }

        const auto path = args["file"].toString();
        if (path.isEmpty()) { kit->clearPad (pad); sessionChanged = true; complete (error ({})); return true; }

        juce::String problem;
        if (! kit->loadSample (pad, juce::File (path), problem))
        {
            complete (error (problem.isNotEmpty() ? problem : "That sample couldn't be loaded."));
            return true;
        }
        sessionChanged = true;
        complete (error ({}));
        return true;
    }

    if (command == "kitPad")
    {
        // A Kit pad's pan from the rack (-1..1). The Kit's own parameter, so it is saved with the
        // instrument and not an undo step, like turning the knob in the Kit's window.
        auto* instrument = dynamic_cast<micfx::inst::InstrumentProcessor*> (engine.getInstrument (arg (args, "track", -1)).get());
        auto* kit = instrument != nullptr ? micfx::inst::asKit (instrument->getEngine()) : nullptr;
        if (kit == nullptr) { complete (error ("This track's instrument isn't a Kit.")); return true; }

        const auto pad = micfx::inst::KitSampler::padForNote (arg (args, "note", 36));
        if (! micfx::inst::KitSampler::isPad (pad)) { complete (error ("The Kit's pads are the notes 36 to 51.")); return true; }

        if (args.hasProperty ("pan"))
            if (auto* parameter = instrument->getState().getParameter ("p" + juce::String (pad) + "Pan"))
                parameter->setValueNotifyingHost (parameter->convertTo0to1 (juce::jlimit (-1.0f, 1.0f, (float) (double) args["pan"])));
        sessionChanged = true;
        complete (error ({}));
        return true;
    }

    if (command == "liveNote")
    {
        // With a track: that track's instrument only, armed or not (auditioning a row).
        const auto note = juce::jlimit (0, 127, arg (args, "note", 60));
        const auto velocity = juce::jlimit (0, 127, arg (args, "velocity", 100));
        const auto message = velocity > 0 ? juce::MidiMessage::noteOn (1, note, (juce::uint8) velocity)
                                          : juce::MidiMessage::noteOff (1, note);
        if (args.hasProperty ("track"))
            engine.addLiveMidi (message, arg (args, "track", -1));
        else
            engine.addLiveMidi (message);
        complete (error ({}));
        return true;
    }

    return false;
}

juce::String DawBridge::getUndoName() const
{
    auto& undo = edit.getUndoManager();
    return undo.canUndo() ? undo.getUndoDescription() : juce::String();
}

juce::String DawBridge::getRedoName() const
{
    auto& undo = edit.getUndoManager();
    return undo.canRedo() ? undo.getRedoDescription() : juce::String();
}

//==============================================================================
bool DawBridge::handlePatterns (const juce::String& command, const juce::var& args, Complete& complete)
{
    const auto ok = [&] { complete (error ({})); };
    const auto id = arg (args, "id", -1);

    // Starter patterns (StarterContent.h): the list for the library, and one made into a pattern
    // of the project. { name, track? } -> { pattern, track }. The part goes on `track` if it's a
    // MIDI track; else on the first MIDI track that suits it (a Kit for drums, any other
    // instrument otherwise); else on a new MIDI track.
    if (command == "starterContent")
    {
        juce::Array<juce::var> patterns, kits;
        for (const auto& p : micfx::starter::getPatterns())
            patterns.add (object ({ { "name", p.name }, { "category", p.category }, { "beats", p.beats }, { "drum", p.drum } }));
        for (const auto& kit : micfx::starter::getKitNames())
            kits.add (kit);
        complete (object ({ { "ok", true }, { "error", juce::String() }, { "patterns", patterns }, { "kits", kits } }));
        return true;
    }

    if (command == "addStarterPattern")
    {
        const micfx::starter::Pattern* found = nullptr;
        for (const auto& p : micfx::starter::getPatterns())
            if (p.name == args["name"].toString())
                found = &p;
        if (found == nullptr) { complete (error ("There's no such starter pattern.")); return true; }

        const auto isKit = [&] (const juce::ValueTree& track)
        {
            return edit.getInstrument ((int) track[ids::id])[ids::plugin].toString() == "builtin:kit";
        };

        auto track = edit.getTrack (arg (args, "track", -1));
        if (! track.isValid() || ! daw::Edit::isMidiTrack (track))
        {
            track = {};
            for (const auto& candidate : edit.getTracks())
                if (daw::Edit::isMidiTrack (candidate) && isKit (candidate) == found->drum)
                {
                    track = candidate;
                    break;
                }
        }
        if (! track.isValid())
        {
            auto info = processor.getPluginHost().findInstrument (found->drum ? "builtin:kit" : juce::String()).value_or (daw::instruments::getDefault());
            track = edit.addMidiTrack (found->drum ? "Drums" : found->category, info, -1);
        }

        const auto trackId = (int) track[ids::id];
        const auto patternId = (int) edit.addPattern (found->name, found->beats)[ids::id];
        edit.ensurePart (patternId, trackId);

        std::set<int> rows;
        for (const auto& n : found->notes)
        {
            edit.addPatternNote (patternId, trackId, n.pitch, n.time, n.length, n.velocity);
            rows.insert (n.pitch);
        }
        if (found->drum)
        {
            edit.setPartDrum (patternId, trackId, true);
            edit.setPartRows (patternId, trackId, juce::Array<int> (std::vector<int> (rows.begin(), rows.end()).data(), (int) rows.size()));
        }
        edit.setPatternColour (patternId, found->category == "Drums" ? "#e8825a" : found->category == "Bass" ? "#5a9be8"
                                        : found->category == "Chords" ? "#a97be8" : "#5ac98a");
        complete (object ({ { "ok", true }, { "error", juce::String() }, { "pattern", patternId }, { "track", trackId } }));
        return true;
    }

    if (command == "addPattern")
    {
        if (args.hasProperty ("from"))
        {
            const auto copy = edit.duplicatePattern (arg (args, "from", -1));
            complete (copy >= 0 ? juce::var (copy) : error ("There's no such pattern."));
            return true;
        }

        complete (edit.addPattern (args["name"].toString(), arg (args, "length", 0.0))[ids::id]);
        return true;
    }

    if (command == "setPattern")
    {
        if (! edit.getPattern (id).isValid()) { complete (error ("There's no such pattern.")); return true; }
        if (args.hasProperty ("name"))   edit.setPatternName (id, args["name"].toString());
        if (args.hasProperty ("colour")) edit.setPatternColour (id, args["colour"].toString());
        if (args.hasProperty ("length")) edit.setPatternLength (id, args["length"]);
        if (args.hasProperty ("step"))   edit.setPatternStep (id, args["step"]);
        if (args.hasProperty ("swing"))  edit.setPatternSwing (id, args["swing"]);
        ok();
        return true;
    }

    if (command == "removePattern") { edit.removePattern (id); ok(); return true; }

    const auto patternId = arg (args, "pattern", -1);
    const auto trackId = arg (args, "track", -1);

    if (command == "splitPattern")
    {
        if (! edit.getPattern (id).isValid()) { complete (error ("There's no such pattern.")); return true; }
        juce::Array<juce::var> made;
        for (auto pattern : edit.splitPatternByTrack (id))
            made.add (pattern);
        if (made.isEmpty()) { complete (error ("This pattern has no notes to split.")); return true; }
        complete (object ({ { "ok", true }, { "error", juce::String() }, { "patterns", made } }));
        return true;
    }

    if (command == "setPartMutes")
    {
        // Mute or solo rows across the pattern's tracks in one step: parts [{ track, mute
        // (the whole part), muted (drum rows) }].
        if (! edit.getPattern (patternId).isValid()) { complete (error ("There's no such pattern.")); return true; }
        if (auto* list = args["parts"].getArray())
            for (const auto& item : *list)
            {
                const auto track = arg (item, "track", -1);
                if (! daw::Edit::isMidiTrack (edit.getTrack (track)))
                    continue;
                if (item.hasProperty ("mute") && (bool) edit.getPart (patternId, track).getProperty (ids::mute, false) != (bool) item["mute"])
                    edit.setPartMute (patternId, track, item["mute"]);
                if (auto* notes = item["muted"].getArray())
                {
                    juce::Array<int> muted;
                    for (const auto& note : *notes)
                        muted.add ((int) note);
                    edit.setPartMuted (patternId, track, muted);
                }
            }
        ok();
        return true;
    }

    if (command == "setPart" || command == "editPattern" || command == "setSteps")
    {
        if (! edit.getPattern (patternId).isValid()) { complete (error ("There's no such pattern.")); return true; }
        if (! daw::Edit::isMidiTrack (edit.getTrack (trackId))) { complete (error ("Patterns play on MIDI tracks.")); return true; }
    }

    if (command == "setPart")
    {
        edit.ensurePart (patternId, trackId);
        if (args.hasProperty ("drum"))     edit.setPartDrum (patternId, trackId, args["drum"]);
        if (args.hasProperty ("stepNote")) edit.setPartStepNote (patternId, trackId, args["stepNote"]);
        if (args.hasProperty ("mute"))     edit.setPartMute (patternId, trackId, args["mute"]);
        if (auto* muted = args["muted"].getArray())
        {
            juce::Array<int> notes;
            for (const auto& note : *muted)
                notes.add ((int) note);
            edit.setPartMuted (patternId, trackId, notes);
        }
        if (auto* levels = args["levels"].getDynamicObject())
            for (const auto& level : levels->getProperties())
                edit.setPartLevel (patternId, trackId, level.name.toString().getIntValue(), (float) (double) level.value);
        if (auto* rows = args["rows"].getArray())
        {
            juce::Array<int> notes;
            for (const auto& note : *rows)
                notes.add ((int) note);
            edit.setPartRows (patternId, trackId, notes);
        }
        ok();
        return true;
    }

    if (command == "editPattern")
    {
        const auto part = edit.ensurePart (patternId, trackId);
        const auto inPart = [&] (const juce::ValueTree& note) { return note.isValid() && note.getParent() == part; };

        if (auto* removed = args["remove"].getArray())
            for (const auto& noteId : *removed)
                if (inPart (edit.getNote (noteId)))
                    edit.removeNote (noteId);

        if (auto* changed = args["change"].getArray())
            for (const auto& n : *changed)
            {
                const auto note = edit.getNote (n["id"]);
                if (! inPart (note))
                    continue;

                edit.setNote (n["id"], arg (n, "pitch", (int) number (note, ids::pitch)), arg (n, "time", number (note, ids::time)),
                              arg (n, "length", number (note, ids::length)), arg (n, "velocity", (int) number (note, ids::velocity)));
            }

        juce::Array<juce::var> added;
        if (auto* notes = args["add"].getArray())
            for (const auto& n : *notes)
                added.add (edit.addPatternNote (patternId, trackId, n["pitch"], n["time"], n["length"], arg (n, "velocity", 100))[ids::id]);

        complete (object ({ { "ok", true }, { "error", juce::String() }, { "added", added } }));
        return true;
    }

    if (command == "setSteps")
    {
        std::vector<std::pair<int, int>> steps;
        if (auto* list = args["steps"].getArray())
            for (const auto& item : *list)
                if (auto* pair = item.getArray(); pair != nullptr && pair->size() >= 2)
                    steps.emplace_back ((int) (*pair)[0], (int) (*pair)[1]);

        edit.setSteps (patternId, trackId, arg (args, "pitch", daw::Edit::defaultStepNote), steps, arg (args, "anyPitch", false));
        ok();
        return true;
    }

    if (command == "addPatternClip")
    {
        const auto clip = edit.addPatternClip (patternId, arg (args, "start", 0.0), arg (args, "length", 0.0), arg (args, "row", 0));
        if (clip.isValid() && args.hasProperty ("offset"))
            edit.setPatternClipOffset ((int) clip[ids::id], arg (args, "offset", 0.0));
        if (clip.isValid() && arg (args, "mute", false))
            edit.setPatternClipMute ((int) clip[ids::id], true);
        complete (clip.isValid() ? clip[ids::id] : error ("There's no such pattern."));
        return true;
    }

    if (command == "setPatternClip")
    {
        const auto clip = edit.getPatternClip (id);
        if (! clip.isValid()) { complete (error ("There's no such pattern block.")); return true; }

        if (args.hasProperty ("start") || args.hasProperty ("length") || args.hasProperty ("row"))
            edit.setPatternClip (id, arg (args, "start", number (clip, ids::start)), arg (args, "length", number (clip, ids::length)),
                                 arg (args, "row", (int) number (clip, ids::row)));
        if (args.hasProperty ("mute"))
            edit.setPatternClipMute (id, args["mute"]);
        if (args.hasProperty ("offset"))
            edit.setPatternClipOffset (id, arg (args, "offset", 0.0));
        if (args.hasProperty ("pattern"))
        {
            if (! edit.getPattern (patternId).isValid()) { complete (error ("There's no such pattern.")); return true; }
            edit.setPatternClipPattern (id, patternId);
        }
        ok();
        return true;
    }

    if (command == "addPatternClips")
    {
        // The Draw tool's stroke: blocks of one pattern at several starts (beats), one undo
        // step. Each goes on the first free row. -> [ids]
        if (! edit.getPattern (patternId).isValid()) { complete (error ("There's no such pattern.")); return true; }
        const auto length = arg (args, "length", 0.0);
        juce::Array<juce::var> added;
        if (auto* starts = args["starts"].getArray())
            for (const auto& start : *starts)
            {
                const auto at = juce::jmax (0.0, (double) start);
                const auto size = length > 0.0 ? length : daw::Edit::getPatternLength (edit.getPattern (patternId));
                added.add (edit.addPatternClip (patternId, at, size, edit.findFreePatternRow (at, size))[ids::id]);
            }
        complete (juce::var (added));
        return true;
    }

    if (command == "removePatternClips")
    {
        if (auto* list = args["ids"].getArray())
            for (const auto& clip : *list)
                edit.removePatternClip ((int) clip);
        ok();
        return true;
    }

    if (command == "removePatternClip") { edit.removePatternClip (id); ok(); return true; }

    if (command == "splitPatternClip")
    {
        // The Cut tool on a block: {id, at (beats)} -> the right half's id.
        const auto right = edit.splitPatternClip (id, arg (args, "at", 0.0));
        complete (right >= 0 ? juce::var (right) : error ("Cut inside the block."));
        return true;
    }

    if (command == "makePatternUnique")
    {
        const auto copy = edit.makePatternUnique (id);
        complete (copy >= 0 ? juce::var (copy) : error ("There's no such pattern block."));
        return true;
    }

    if (command == "patternRecord")
    {
        // The looper: record into the pattern while it loops. `track` is armed when no MIDI
        // track is (the selected row's track). Stopping keeps playing.
        if (args.hasProperty ("snap"))
            engine.setPatternSnap (args["snap"]);

        if (! arg (args, "on", false))
        {
            engine.finishPatternRecording();
            sessionChanged = true;
            ok();
            return true;
        }

        if (engine.getPatternMode() < 0) { complete (error ("Switch to Pattern mode first.")); return true; }
        if (engine.isRecording())        { complete (error ("Already recording.")); return true; }

        const auto tracks = edit.getTracks();
        const auto anyArmed = std::any_of (tracks.begin(), tracks.end(), [] (const auto& t) { return (bool) t[ids::arm] && daw::Edit::isMidiTrack (t); });
        if (! anyArmed && daw::Edit::isMidiTrack (edit.getTrack (trackId)))
            edit.setTrackArm (trackId, true);

        engine.setMidiRecordingLatency (roundTripLatency() / 2);
        const auto failed = engine.startRecording (getRecordingFolder());
        sessionChanged = true;
        complete (error (failed));
        return true;
    }

    if (command == "patternToClips")
    {
        if (! edit.getPatternClip (id).isValid()) { complete (error ("There's no such pattern block.")); return true; }
        juce::Array<juce::var> clips;
        for (auto clip : edit.patternClipToMidiClips (id))
            clips.add (clip);
        complete (object ({ { "ok", true }, { "error", juce::String() }, { "clips", clips } }));
        return true;
    }

    if (command == "clipToPattern")
    {
        const auto made = edit.midiClipToPattern (id);
        if (const auto part = edit.getPattern (made).getChildWithName (ids::PART); part.isValid())
        {
            const auto names = describeKeyNames ((int) part[ids::track]);
            if (auto* list = names.getDynamicObject(); list != nullptr && ! list->getProperties().isEmpty())
                edit.setPartDrum (made, (int) part[ids::track], true); // a drum kit: a row per sound
        }
        complete (made >= 0 ? juce::var (made) : error ("Pick a MIDI clip first."));
        return true;
    }

    // The clip launcher. Playing: launchSlot { track, slot }, stopSlot { track }, launchScene
    // { row }, stopAllSlots, backToSong (not edits). Editing: addSlotFromClip { clip, track,
    // row } -> slot id, addMidiSlot { track, row, beats? } -> slot id, moveSlot { slot, track,
    // row, copy? } -> slot id, removeSlot { slot }, setSlot { slot, beats?, loop?, name? },
    // setScenes { count }, insertScene / removeScene / duplicateScene { row },
    // setSceneName { row, name }, setLaunchQuantize { value }.
    if (command == "launchSlot")
    {
        const auto trackId = arg (args, "track", -1), slotId = arg (args, "slot", -1);
        const auto slot = edit.getSlot (slotId);
        if (! slot.isValid() || (int) slot.getParent()[ids::id] != trackId) { complete (error ("There's no such clip in the launcher.")); return true; }
        if (engine.isRecording()) { complete (error ("Stop recording first.")); return true; }
        engine.launchSlot (trackId, slotId);
        ok();
        return true;
    }

    if (command == "stopSlot")
    {
        const auto trackId = arg (args, "track", -1);
        if (! edit.getTrack (trackId).isValid()) { complete (error ("There's no such track.")); return true; }
        engine.stopSlot (trackId);
        ok();
        return true;
    }

    if (command == "launchScene")
    {
        const auto row = arg (args, "row", -1);
        if (row < 0 || row >= edit.getSceneCount()) { complete (error ("There's no such scene.")); return true; }
        if (engine.isRecording()) { complete (error ("Stop recording first.")); return true; }
        engine.launchScene (row);
        ok();
        return true;
    }

    // Recording a performance into the song: { on } (off writes it, one undo step) -> { ok, clips }.
    if (command == "launchRecord")
    {
        if (arg (args, "on", false))
        {
            if (engine.isRecording()) { complete (error ("Stop recording first.")); return true; }
            engine.startPerformance();
            complete (object ({ { "ok", true }, { "error", juce::String() }, { "clips", 0 } }));
        }
        else
            complete (object ({ { "ok", true }, { "error", juce::String() }, { "clips", finishPerformance() } }));
        sessionChanged = true;
        return true;
    }

    if (command == "stopAllSlots") { engine.stopAllSlots(); ok(); return true; }
    if (command == "backToSong")   { engine.backToSong(); ok(); return true; }

    if (command == "addSlotFromClip")
    {
        const auto clip = edit.getClip (arg (args, "clip", -1));
        const auto track = edit.getTrack (arg (args, "track", -1));
        if (! clip.isValid() || ! track.isValid()) { complete (error ("Pick a clip and a track.")); return true; }
        if (daw::Edit::isMidiClip (clip) != daw::Edit::isMidiTrack (track))
        {
            complete (error (daw::Edit::isMidiClip (clip) ? "MIDI clips go on MIDI tracks." : "Audio clips go on audio tracks."));
            return true;
        }
        const auto made = edit.addSlotFromClip ((int) clip[ids::id], (int) track[ids::id], arg (args, "row", 0));
        complete (made >= 0 ? juce::var (made) : error ("That clip can't go in the launcher."));
        return true;
    }

    if (command == "addMidiSlot")
    {
        const auto track = edit.getTrack (arg (args, "track", -1));
        if (! track.isValid() || ! daw::Edit::isMidiTrack (track)) { complete (error ("New launcher clips go on MIDI tracks.")); return true; }
        const auto made = edit.addMidiSlot ((int) track[ids::id], arg (args, "row", 0), arg (args, "beats", 0.0));
        complete (made >= 0 ? juce::var (made) : error ("There's no such scene."));
        return true;
    }

    if (command == "moveSlot")
    {
        const auto made = edit.moveSlot (arg (args, "slot", -1), arg (args, "track", -1), arg (args, "row", 0), arg (args, "copy", false));
        complete (made >= 0 ? juce::var (made) : error ("It can't go there (audio clips go on audio tracks, MIDI on MIDI tracks)."));
        return true;
    }

    if (command == "removeSlot" || command == "setSlot")
    {
        const auto slotId = arg (args, "slot", -1);
        if (! edit.getSlot (slotId).isValid()) { complete (error ("There's no such clip in the launcher.")); return true; }
        if (command == "removeSlot")
            edit.removeSlot (slotId);
        if (args.hasProperty ("beats")) edit.setSlotBeats (slotId, arg (args, "beats", 4.0));
        if (args.hasProperty ("loop"))  edit.setSlotLoop (slotId, arg (args, "loop", true));
        if (args.hasProperty ("name"))  edit.setSlotName (slotId, args["name"].toString());
        ok();
        return true;
    }

    // A slot onto its track's timeline: { slot, start (s), passes? (1), length? (s; else the
    // passes) } -> { ok, clips }.
    if (command == "writeSlot")
    {
        const auto slot = edit.getSlot (arg (args, "slot", -1));
        if (! slot.isValid()) { complete (error ("There's no such clip in the launcher.")); return true; }
        const auto start = juce::jmax (0.0, arg (args, "start", 0.0));
        const auto tempo = edit.getTempoMap();
        const auto pass = tempo.toSeconds (tempo.toBeats (start) + daw::Edit::getSlotBeats (slot)) - start;
        const auto length = args.hasProperty ("length") ? arg (args, "length", pass) : pass * juce::jlimit (1, 256, arg (args, "passes", 1));
        juce::Array<juce::var> made;
        for (auto clip : edit.writeSlotToTimeline ((int) slot[ids::id], start, length))
            made.add (clip);
        complete (object ({ { "ok", true }, { "error", juce::String() }, { "clips", made } }));
        return true;
    }

    if (command == "setScenes")      { edit.setSceneCount (arg (args, "count", daw::Edit::defaultScenes)); ok(); return true; }
    if (command == "insertScene")    { edit.insertScene (arg (args, "row", edit.getSceneCount())); ok(); return true; }
    if (command == "removeScene")    { edit.removeScene (arg (args, "row", -1)); ok(); return true; }
    if (command == "duplicateScene") { edit.duplicateScene (arg (args, "row", -1)); ok(); return true; }
    if (command == "setSceneName")   { edit.setSceneName (arg (args, "row", -1), args["name"].toString()); ok(); return true; }

    if (command == "setLaunchQuantize")
    {
        if (! daw::Edit::getLaunchQuantizeKeys().contains (args["value"].toString())) { complete (error ("Pick none, beat, bar, 2bars or 4bars.")); return true; }
        edit.setLaunchQuantize (args["value"].toString());
        ok();
        return true;
    }

    if (command == "patternMode")
    {
        // Not an edit: which loop plays. -1 is Song mode.
        const auto wanted = arg (args, "pattern", -1);
        if (wanted >= 0 && ! edit.getPattern (wanted).isValid()) { complete (error ("There's no such pattern.")); return true; }
        if (wanted >= 0 && engine.isRecording()) { complete (error ("Stop recording first.")); return true; }
        engine.setPatternMode (wanted);
        sessionChanged = true;
        ok();
        return true;
    }

    return false;
}
