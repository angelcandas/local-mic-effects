#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include "PluginProcessor.h"

#include <optional>
#include "daw/Exporter.h"
#include "daw/Templates.h"
#include "daw/AutomationRecorder.h"
#include "analysis/MixAssistant.h"
#include "analysis/MixCorrect.h"
#include "analysis/ToMidi.h"
#include "analysis/MixCheck.h"
#include "analysis/Structure.h"
#include "stems/StemSplitter.h"
#include "DawActions.h"
#include "McpServer.h"

// Connects the web UI's DAW screen (ui/daw.js) to the processor's DAW session.
//
// The UI calls one native function, daw (command, args), and listens for:
//   "dawSession"  the whole session (tracks, clips, inserts, master, project), after
//                 any change
//   "dawStatus"   transport, recording and meters, 30 times a second (while in DAW mode)
//   "dawExport"   { progress } while an export runs, then { done, error, files }
//   "dawStems"    { state: "downloading" | "loading" | "splitting", progress } while a
//                 song splits into stems, then { state: "done", tracks } / "cancelled" /
//                 { state: "error", error }
//   "dawPlugins"  { scanning, progress, count, failed } while a plugin scan runs and
//                 when it ends (refresh the "instruments" list, with its `effects`, then)
//   "dawAutoMix"  { state: "analysing", progress } while Auto Mix listens, then
//                 { state: "ready", plan... } (see describeAutoMix), or "cancelled"/"error"
//   "dawMixCheck" { state: "analysing", progress } while Mix Check listens, then
//                 { state: "ready", report... } (see describeMixCheck), "cancelled"/"error";
//                 { state: "fixed", index } after a Fix
//   "dawTakeComp" { state: "analysing", progress } while Auto Comp listens to the takes,
//                 then { state: "done", tracks: [{ track, picks, summary }] }, "cancelled"
//                 or { state: "error", error }
//   "dawKey"      { state: "analysing", progress } while the key is detected, then
//                 { state: "ready", key... } (see describeKey), or "cancelled"
//   "dawChords"   { state: "analysing", progress } while the chord track is detected, then
//                 { state: "done", count, chords } (one undo step), "cancelled" or { state: "error", error }
//   "dawSongMap"  { state: "analysing", progress } while the song map listens, then
//                 { state: "ready", map... } (see describeSongMap), "cancelled" or
//                 { state: "error", error }
// "actions.list" and "actions.run" { name, args } are the named, typed actions an AI (or the
// command box) drives the app with; see DawActions.h.
// "aiControl" { action: "state" | "set" (on) | "copy" | "newToken" }: the settings switch for the local
// MCP server (src/McpServer.h); answers { on, running, port, command, config }.
// See handle() for the commands. Message thread only.
class DawBridge final : private juce::ValueTree::Listener
{
    friend class DawActions;

public:
    // What Undo and Redo would do ("Move clip"), empty when there is nothing; for the app's Edit menu.
    juce::String getUndoName() const;
    juce::String getRedoName() const;

    using Emit = std::function<void (const juce::Identifier& event, const juce::var& payload)>;
    using Complete = std::function<void (juce::var)>;

    DawBridge (PluginProcessor&, juce::PropertiesFile& settings, Emit, std::function<juce::int64()> roundTripLatency);
    ~DawBridge() override;

    void handle (const juce::String& command, const juce::var& args, Complete);

    // From the editor's 30 Hz timer.
    void tick();

    juce::var describeSession();
    static juce::var describeRanges (const std::vector<std::pair<double, double>>&);

    static bool isAvailable(); // DAW mode is a standalone-app feature

    // The audio interface's open inputs by name, in the order the engine gets them (set
    // by the app's editor). Without it, "Input 1", "Input 2"... from the processor.
    std::function<juce::StringArray()> inputNames;

    // What the file commands do once a file is picked (public for the tests, which can't
    // click through a file chooser). Each returns { ok, error, ... } like handle().
    juce::var openProject (const juce::File& picked);       // a project folder, or any file in one
    juce::var newProject (const juce::File& folder);
    // A new project from a template: "builtin:<key>" or "user:<name>" (see daw/Templates.h).
    juce::var newFromTemplate (const juce::File& folder, const juce::String& source);
    juce::var saveProjectAs (const juce::File& folder);
    // start < 0: at the playhead. trackId not a track: on a new track.
    // -> { ok, error, track, clip, start, loop? { from, to, bars } }. `match`: a loop (see
    // daw/Loops.h) starts on the nearest bar and plays at the project's tempo (musical mode).
    // `continueStep`: part of the previous command's undo step (the Draw tool's stroke).
    juce::var importAudio (const juce::File& file, int trackId, double start = -1.0, bool match = false, bool continueStep = false);
    // A .mid file: each of its parts becomes a MIDI track with a clip (see daw/MidiFileIO.h).
    juce::var importMidi (const juce::File& file, int trackId, double start = -1.0);
    // Missing audio files: `picked` is a file (it replaces `path` when given, and its folder
    // is searched for the others) or a folder, searched with its subfolders for each missing
    // file by name. Every clip and take on a found file is pointed at it, one undo step.
    // Answers { ok, error, relinked, missing } (missing: how many are still lost).
    juce::var relinkMissing (const juce::File& picked, const juce::String& path = {});

    // The library sidebar (ui/browser.js): the places it shows, and one folder's
    // subfolders and audio files.
    juce::var describePlaces() const;                  // -> { ok, places: [{ name, path, kind, removable }] }
    juce::var browseFolder (const juce::File&) const;  // -> { ok, error, path, name, folders, files }

    // Puts finished stems (in stems::Stem order) on new tracks under the clip's track,
    // lined up with the clip, and mutes the clip. One undo step. -> { ok, error, tracks }
    juce::var addStemTracks (const juce::ValueTree& clip, int trackId, const std::vector<juce::File>&);

    // Puts loop layers (files in layer order, with their level in dB and mute) on new tracks
    // "Loop 1"..., each repeated `repeats` times from the start of the song. With bpm > 0,
    // sets the project's tempo and beats per bar first. One undo step. -> { ok, error, tracks }
    struct LoopLayer { juce::File file; float gainDecibels = 0.0f; bool muted = false; };
    juce::var addLoopTracks (const std::vector<LoopLayer>&, double loopSeconds, int repeats, double bpm, int beatsPerBar);

    // Live mode's sing-along rows as DAW tracks: each row (backing track or recording) on its
    // own track at its place, with its level and mute. One undo step. -> { ok, error, tracks }
    struct SingAlongRow { juce::File file; juce::String name; double startSeconds = 0.0, lengthSeconds = 0.0;
                          float gainDecibels = 0.0f; bool muted = false; };
    juce::var addSingAlongTracks (const std::vector<SingAlongRow>&);

    // The practice guide (a lane of notes to sing along to, no sound): Practice sends its melody
    // along with the song's tracks. `notes` are { start, end, pitch } in seconds. One undo step.
    void setPracticeGuide (const juce::String& name, const std::vector<daw::Edit::GuideNote>& notes);

    // The tests run outside the standalone app; this lets them switch DAW mode on.
    static inline bool availableForTesting = false;

private:
    // False once the bridge is gone: work finishing on other threads checks it.
    std::shared_ptr<bool> alive = std::make_shared<bool> (true);

    juce::var describeStatus();
    juce::var describeInserts (const juce::ValueTree& trackOrMaster) const;
    juce::var describeMacros (const juce::ValueTree& channel) const;
    juce::var describeInstrument (const juce::ValueTree& track) const;
    juce::var describeNotes (const juce::ValueTree& clip) const;
    juce::var describeControllers (const juce::ValueTree& clip) const;

    // MIDI tracks, notes and instruments (see the commands in DawBridge.cpp). Returns
    // false if `command` isn't one of them.
    bool handleMidi (const juce::String& command, const juce::var& args, Complete&);
    // The step sequencer's commands (patterns, parts, steps, pattern blocks, pattern mode).
    bool handlePatterns (const juce::String& command, const juce::var& args, Complete&);
    int finishPerformance(); // the clip launcher's performance recording, written as one undo step
    juce::var describePatterns() const;
    juce::var describePatternClips() const;
    juce::var describeKeyNames (int trackId) const;
    juce::var describeKitPans (int trackId) const;
    juce::var describeInstruments() const;
    juce::var addInstrument (int trackId, const juce::String& instrumentId);
    void showInstrumentWindow (int trackId);
    juce::var addPluginInsert (int trackId, const juce::String& pluginId, int index);
    void showPluginWindow (int insertId);
    std::vector<std::pair<int, juce::ValueTree>> getPluginInserts() const; // every effect plugin insert, by id
    void updateInstrumentWindows();
    // Effect plug-ins' parameters: their panel values moved in the plug-in's own window come
    // back into the inserts, and the parameter last moved there is noted (for "Configure").
    void watchPluginParameters();
    juce::var describePluginParameters (int insertId) const;
    juce::var getPeaks (const juce::File&, const daw::warp::Settings& = {});
    juce::var getDetailPeaks (const juce::File&, double start, double end, double seconds, const daw::warp::Settings& = {});

    void setMode (bool daw);
    void rememberProject();
    juce::var describeRecentProjects() const;

    // Live projects: one .micfxlive file holding the Live sound (effects, scenes, macros,
    // sing-along rows). DAW projects are .micfx folders. Only one of the two is open at a time.
    void rememberRecent (const juce::File& file, bool isLive);
    juce::var describeProjects() const;
    juce::String saveLiveProject (const juce::File& file);
    juce::var openLiveProject (const juce::File& file);
    juce::var newLiveProject (const juce::File& file);
    void autosaveLive();
    void closeDawProject(); // closes the DAW project and empties the session (no saving)
    juce::File liveFile;    // the open Live project, or none
    int liveAutosaveTicks = 0;
    juce::var describeTemplates() const;
    void applyBuiltInTemplate (const daw::templates::Template&);
    juce::File getRecordingFolder() const;
    void loadPresetInto (int trackId, int presetIndex);
    void startExport (const juce::var& args, const juce::File& destination);

    // Split into stems (src/stems/StemSplitter.h): downloads the model the first time,
    // then separates on background threads.
    juce::var handleStems (const juce::var& args);
public:
    // Commands on a time range (the arrangement's Range tool), one undo step each.
    // { action, start, end, tracks? }: "split" cuts the covered tracks' clips at both ends,
    // "delete" removes what lies inside, "duplicate" copies it to just after the range
    // (over what was there), "deleteTime" removes the range from every track and pulls
    // the rest of the song (clips, markers, pattern blocks) left, "insertSilence" pushes
    // everything from the start right by the range's length. -> { ok, error, clips }
    juce::var editTimeRange (const juce::var& args);
    // Bounce to a new track: the file (a render of `sourceTrackId` alone, see
    // Exporter::exportTrack) on a new audio track right under it from `startSeconds`, and the
    // source muted, in one undo step. Answers { ok, error, track }.
    juce::var addBouncedTrack (int sourceTrackId, const juce::File&, double startSeconds);
    // Freeze: the render becomes what the track plays (see Edit::freezeTrack).
    juce::var applyFreeze (int trackId, const juce::File&, double startSeconds);

private:
    juce::var handleRebalance (const juce::var& args);

    // Auto Mix (src/analysis/MixAssistant.h): analysis runs on a background thread;
    // planning and applying on the message thread.
    juce::var handleAutoMix (const juce::var& args, Complete&);
    void startAutoMix (const juce::File& reference);
    bool startAutoMixSplit();
    void replanAutoMix();
    void readAutoMixEffects (const juce::var& effects);
    void readAutoMixMode (const juce::var& args); // mode, focus
    static juce::var describeMasterTemplates();
    static std::optional<analysis::Role> guessRoleFromTrack (const juce::ValueTree& track);
    juce::var describeAutoMix() const;
    juce::var describeAutoMixTags() const;

    // Mix Check (src/analysis/MixCheck.h): measures the tracks and the mix on a background
    // thread; the report and the fixes are built on the message thread.
    juce::var handleMixCheck (const juce::var& args, Complete&);
    juce::var describeMixCheck() const;
    analysis::CheckContext buildMixCheckContext() const;

    // Take lanes and comping (daw::Edit "Takes and comping"), and Auto Comp
    // (src/analysis/TakeComp.h), which listens on a background thread.
    juce::var handleTakes (const juce::var& args);
    void finishTakeComp();

    // Convert to MIDI (src/analysis/ToMidi.h): the analysis runs on a background thread, the
    // notes go in on the message thread as one undo step.
    juce::var handleToMidi (const juce::var& args);
    void finishToMidi();
    struct ToMidiJob;
    std::shared_ptr<ToMidiJob> toMidiJob;

    // Build backing vocals (src/analysis/Harmony.h, src/daw/BackingVocals.h): the lead's pitch
    // and the other tracks' chords are found on a background thread, the voices go in on the
    // message thread as one undo step.
    juce::var handleBackingVocals (const juce::var& args);
    void finishBackingVocals();
    void finishBackingRender();
    struct BackingJob;
    std::shared_ptr<BackingJob> backingJob;
    struct BackingRender;
    std::shared_ptr<BackingRender> backingRender;

    // Song key (src/analysis/Key.h): detection runs on a background thread.
    juce::var handleKey (const juce::var& args);
    void finishKeyDetection();
    juce::var handleFit (const juce::var& args);
    void finishFit();
    juce::var describeKey() const;
    // The chord track (market item 9): detection from the tracks that aren't voices runs on
    // a background thread; editing by name.
    juce::var handleChords (const juce::var& args);
    void finishChords();
    juce::var describeChords() const;
    juce::var handleGuide (const juce::var& args);
    juce::var describeGuide() const;
    juce::var guideFromMidi (const juce::File& file, double start);
    int setAutotunesToKey();

    // Song map (src/analysis/Structure.h): sections, bars and the performance's tempo.
    juce::var handleSongMap (const juce::var& args);
    void finishSongMap();
    juce::var describeSongMap() const;
    struct SongMapJob;
    std::shared_ptr<SongMapJob> songMapJob;
    std::optional<analysis::structure::SongMap> lastSongMap;
    double lastSongMapOffset = 0.0; // seconds from the session's start to the analysed audio's start
    int lastSongMapClip = -1;       // the clip analysed, -1 for the whole mix
    void withChooser (const juce::String& title, const juce::File& start, const juce::String& patterns, int flags,
                      std::function<juce::var (const juce::File&)> action, Complete);

    void valueTreePropertyChanged (juce::ValueTree&, const juce::Identifier& property) override { if (property != daw::ids::viewState) sessionChanged = true; }
    void valueTreeChildAdded (juce::ValueTree&, juce::ValueTree&) override            { sessionChanged = true; }
    void valueTreeChildRemoved (juce::ValueTree&, juce::ValueTree&, int) override     { sessionChanged = true; }
    void valueTreeChildOrderChanged (juce::ValueTree&, int, int) override             { sessionChanged = true; }

    PluginProcessor& processor;
    daw::Edit& edit;
    daw::DawEngine& engine;
    daw::Project& project;
    juce::PropertiesFile& settings;
    bool matchLoops = settings.getBoolValue ("dawMatchLoops", true); // the library's "Match loops to the tempo"
    daw::AutomationRecorder automationRecorder { edit, &engine };   // writing automation from knob moves
    bool lanesFollowClips = settings.getBoolValue ("dawLanesFollowClips", true); // moving/copying clips takes their automation along
    // A knob of a track moved while the song plays: written to its lane when a write mode is on.
    void recordMove (int trackId, const juce::String& target, float knob);
    void pasteLanesWith (const juce::var& args, const juce::ValueTree& clip);
    Emit emit;
    std::function<juce::int64()> roundTripLatency;
    std::unique_ptr<McpServer> mcpServer; // the local MCP server, only while "AI control" is on
    juce::var handleAiControl (const juce::var& args);
    bool startMcpServer();
    std::unique_ptr<DawActions> actions; // the catalogue behind "actions.list" and "actions.run" (src/DawActions.h)

    bool sessionChanged = true;
    int watchedTrack = -1;                    // whose inserts get live readings
    fx::SpectrumAnalyser spectrumAnalyser;
    bool lastDirty = false, lastCanUndo = false, lastCanRedo = false;

    std::unique_ptr<juce::FileChooser> chooser;

    // Instrument plugin editors, one window per MIDI track, and what the tracks' instruments
    // were last tick (a change redraws the session and closes stale windows).
    std::map<int, std::unique_ptr<juce::Component>> instrumentWindows;
    std::map<int, std::unique_ptr<juce::Component>> pluginWindows; // effect plugin inserts', by insert id
    struct TouchWatch;
    std::map<int, std::unique_ptr<TouchWatch>> touchWatches;      // the same, each plug-in's last moved parameter
    juce::Array<juce::ValueTree> deviceClipboard; // effects copied with copyDevices (copies, not in the edit)
    juce::String instrumentsSeen;
    int scanTicks = 0, inputTicks = 0;
    juce::StringArray lastInputNames;
    juce::StringArray getInputNames() const;
    std::map<juce::String, juce::var> peakCache;

    // A running export (at most one).
    struct ExportJob;
    std::shared_ptr<ExportJob> exportJob;

    // A running "Bounce to a new track" (at most one): the source track, where it starts.
    std::shared_ptr<ExportJob> bounceJob;
    int bounceTrack = -1;
    double bounceStart = 0.0;
    bool bounceIsFreeze = false; // the running render freezes the track instead of bouncing it

    // A running stem split (at most one).
    struct StemJob;
    void finishAutoMixSplit (StemJob&);
    void finishRebalance (StemJob&);
    std::shared_ptr<StemJob> stemJob;

    // Auto Mix: the running analysis (at most one), the last analysis and its plan.
    struct AutoMixJob;
    std::shared_ptr<AutoMixJob> autoMixJob;
    std::optional<analysis::SessionAnalyser::Result> autoMixAnalysis;
    // Track profiles already measured (Auto Mix and key detection share them), so
    // listening again only renders the tracks whose audio changed.
    std::shared_ptr<analysis::ProfileCache> profileCache = std::make_shared<analysis::ProfileCache>();
    std::map<int, analysis::Role> autoMixRoles;
    analysis::MixStyle autoMixStyle = analysis::MixStyle::pop;
    analysis::MixPlan autoMixPlan;
    analysis::MixOptions autoMixOptions; // the effects it may add (the inserts are filled per plan)
    bool autoMixReference = false; // the plan matches a reference song
    std::vector<analysis::TrackPairAlignment> autoMixAlignments; // measured with the last analysis
    // Listen and correct: after a new analysis the plan is rendered once on a copy and its
    // levels corrected (MixCorrect.h); kept until the next analysis or a role change.
    std::optional<analysis::MixCorrection> autoMixCorrection;
    void startAutoMixCheck();
    juce::var describeAutoMixSections() const;
    std::map<int, float> autoMixPans;  // pans the last applied plan set (not yours: planned again)

    // The review list: which moves are ticked (only the ones changed from their default:
    // taste moves start off, the rest on), the five sliders, the Amount, and whether the plan
    // is written into the session now. Saved with the project (ids::autoMixAudition).
    std::map<juce::String, bool> autoMixTicks;
    std::array<float, analysis::numMixGroups> autoMixGroups { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
    float autoMixAmount = 1.0f;
    bool autoMixApplied = false;
    std::map<int, float> autoMixBaseVolumes;    // track volumes before the plan was written
    std::map<int, float> autoMixAppliedVolumes; // and after: a volume still at that is Auto Mix's, not yours
    juce::String autoMixSaved;                  // the saved state last written or read
    float getAutoMixBaseVolume (int trackId, float current) const;
    analysis::ApplyOptions getAutoMixApplyOptions() const;
    bool isAutoMixTicked (const analysis::MixMove&) const;
    void saveAutoMixState();
    void clearAutoMix(); // forgets the plan and its list (what's written stays, as one undo step)
    void restoreAutoMixState();
    void readAutoMixAudition (const juce::var& args); // ticks, groups, amount
    juce::var applyAutoMix (bool replace);
    bool autoMixDirty = false; // the plan changed since it was written
    std::map<juce::String, bool> stereoFiles; // audio files by path: a real stereo image (hasStereoImage)
    bool hasStereoImage (const juce::ValueTree& track);
    bool autoMixSplit = false;
    juce::String autoMixSplitNote;     // split full songs (instrumentals) into stems before listening
    juce::String autoMixReferenceName;

    // Mix Check: the running measurement (at most one), what it measured and the report.
    struct MixCheckJob;
    std::shared_ptr<MixCheckJob> mixCheckJob;
    std::optional<analysis::SessionAnalyser::Result> mixCheckTracks;
    analysis::Profile mixCheckMix;
    analysis::Report mixCheckReport;
    analysis::MixStyle mixCheckStyle = analysis::MixStyle::pop;
    float mixCheckTarget = -14.0f;
    std::map<int, analysis::Role> mixCheckRoles; // by track id, as guessed when it listened
    std::set<int> mixCheckFixed;                 // findings (by index) already fixed since the last run

    // Key detection: the running analysis (at most one) and the last result.
    struct KeyJob;
    std::shared_ptr<KeyJob> keyJob;
    struct ChordsJob;
    std::shared_ptr<ChordsJob> chordsJob;
    struct FitJob;
    std::shared_ptr<FitJob> fitJob; // "Fit to this track" listening
    struct TakeCompJob;
    std::shared_ptr<TakeCompJob> takeCompJob;
    analysis::KeyEstimate lastKey;
    juce::Array<juce::var> lastKeyTracks; // per track: { id, name, key, used }
    bool keyDetected = false;

    JUCE_DECLARE_NON_COPYABLE (DawBridge)
};
