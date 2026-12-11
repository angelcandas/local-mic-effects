#pragma once

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "analysis/Coach.h"
#include "analysis/Lyrics.h"
#include "analysis/Structure.h"
#include "PracticeShift.h"
#include "stems/StemSplitter.h"

#include <functional>
#include <map>
#include <memory>
#include <vector>

class PluginProcessor;

// Practise singing any song (the Practice view in Live mode).
//
// Opening a song splits it into stems once: the voice becomes the guide (played at a
// level you choose, or muted) and the melody to sing (analysis::coach), the rest becomes
// the backing. Both go on the Live tracks, so the usual transport plays them. Everything
// is kept in a cache folder named after the file's contents, so opening the same song
// again is instant.
//
// While the view is open the processor's PitchTap follows the singer; every tick the
// readings go to the page (for the pitch trail) and each note and phrase is scored as it
// passes. Jumping back starts that part over.
//
// Message thread, except the preparation, which runs on its own thread.
class Practice
{
public:
    using Emit = std::function<void (const juce::Identifier&, const juce::var&)>;

    // `deviceLatency`: samples between a sound leaving the app and the singer's answer to
    // it coming back in (the audio interface's output + input latency).
    Practice (PluginProcessor&, juce::PropertiesFile& settings, Emit, std::function<juce::int64()> deviceLatency);
    ~Practice();

    // The page's "practice" function: ("action", { options }) -> result. Actions:
    //   "state"                    -> describe()
    //   "open" { split }           -> { ok }: picks a file; split: false when it's a voice on its own
    //   "openFile" { path, split } -> { ok, error }
    //   "library"                  -> [{ id, name, key, seconds, voiceOnly, opened, hasSource }]: songs prepared before
    //   "openCached" { id }        opens one from the library (no splitting, the original file isn't needed)
    //   "forget" { id }            deletes a song's cached stems
    //   "speed" { speed, semitones } plays the whole song at 0.5..1.5 times the speed and/or up to 12 semitones
    //                              (fractions allowed: cents) higher or lower, each independent of the other.
    //                              Rendered with the warp engine around the playhead first (KeySpeedRender), so it's
    //                              swapped in where the song is within a moment; "practice" { state: "shifting" }
    //                              events give the progress of the rest. Kept in the song's folder for next time.
    //   "quality"                  makes the song in its key and speed now (a big jump) sound better: rendered with the
    //                              warp engine, keeping the voice's formants, into hidden tracks that replace the live
    //                              change (the next change goes back to live); "practice" { state: "shifting" } events follow
    //   "cancel"                   stops a preparation
    //   "view" { open }            the view opened or closed (follows the singer while open)
    //   "guide" { level }          the guide vocal's level (0..1.5 gain, 0 mutes it)
    //   "backing" { level }        the backing music's level (0..1.5 gain), as "guide" does for the voice
    //   "sync" { ms }              moves the picture of the notes -200..200 ms against the sound (to match what you hear)
    //   "reset"                    forgets this pass's scores
    //   "report"                   -> describeReport()
    //   "loop" { phrase, speed, semitones } loops one phrase (with a lead-in), slower and/or in
    //                              another key (rendered with the warp engine); "loopReady" follows
    //   "loop" { section, ... }    loops a section of the song (verse, chorus...: see "sections"),
    //                              with every phrase in it to sing
    //   "sections"                 finds the song's sections (analysis::structure) in the
    //                              background, once per song (kept in its cache folder); a
    //                              "practice" event { state: "sections", sections } follows
    //   "unloop"                   back to the whole song
    //   "takes"                    -> [{ id, name, start, seconds, speed, semitones, muted }]: the recordings over this song
    //   "review" { id }            listens to a take again (its pitch every 20 ms, in the song's time) and scores it against
    //                              the notes it was sung over; "practice" { state: "review", review } follows (see describeReview)
    //   "stopReview"               forgets a running review
    //   "lyrics" { text }          the song's lyrics, pasted (plain lines, or .lrc text with times): plain lines
    //                              are placed on the voice's notes (analysis::lyrics::align); kept in the song's
    //                              folder. Empty text clears them. -> describeLyrics()
    //   "importLyrics"             picks a .lrc or .txt file and does the same; "exportLyrics" saves a .lrc
    //   "alignLyrics" { all }      places the lines again (all: the nudged ones too)
    //   "nudgeLyric" { line, by }  moves a line by `by` seconds of the song as it plays now;
    //                { line, at }  or starts it at `at` (the song's time now, e.g. the playhead)
    // Lyrics are sent in the song's time as it plays (after a speed change or in a loop),
    // in describeSong()'s "lyrics"; "practice" { state: "lyrics", lyrics } after a change.
    //   "setMelody" { notes }      replaces the notes to sing with an edited list ([start, end, pitch, ...] in the song as it is):
    //                              the melody editor's result, kept in the song's folder (melody-edited-v1.txt, which is used
    //                              from then on); scores start over. -> describeSong() notes in the page's own format
    //   "resetMelody"              back to the notes found in the voice (the edits are deleted)
    //   "labels"                   -> { library: [label], annotations: [...] }: the label library and this song's labels
    //   "saveLabels" { library }   replaces the label library (shared by every song, kept in the settings)
    //   "annotate" { kind, time, labels } puts labels on a note or a phrase ("note" | "phrase", `time`: its start in the song
    //                              as it plays now); `labels` is the whole set for it, each { text, icon, colour } (empty
    //                              removes them). Kept in the song's folder; "practice" { state: "annotations" } follows.
    // A label is { id, text, icon, colour }: a cue for the singer (Grit, Prepare position, Slower, Piano, Forte...)
    // drawn above the note or phrase it is on. The annotations are sent in the song's time as it plays, like the lyrics.
    // Samples between the song leaving the app and being heard (the interface's output latency): where the
    // notes are drawn. Without it the picture uses the whole round trip.
    std::function<juce::int64()> outputLatency;

    juce::var handle (const juce::String& action, const juce::var& options);

    // About 30 times a second (the editor's timer).
    void tick();

    // { song, job, guideLevel, backingLevel, open, scores } for the page.
    juce::var describe() const;

    //==============================================================================
    // Preparing a song (background thread; static so the tests can call it).
    enum class Phase { reading, downloading, loading, splitting, listening };

    struct Prepared
    {
        analysis::coach::Song song;
        juce::File backing;  // the song without its voice; empty when the file was a voice alone
        juce::File guide;    // the voice
        juce::File folder;   // the cache folder
        double seconds = 0.0;
        juce::String error;
        bool cancelled = false;
        bool fromCache = false;
        juce::String note;   // e.g. why the GPU wasn't used
        juce::File source;   // the file it was made from (may be gone when opened from the library)
        juce::String name;   // the song's name
        juce::String key;    // e.g. "A minor", or empty when no clear key
        bool voiceOnly = false;
    };

    // The library: every song prepared before, newest first, each in its own cache folder.
    struct LibraryEntry
    {
        juce::File folder;
        juce::String name, key;
        juce::File source;
        double seconds = 0.0;
        bool voiceOnly = false;
        juce::int64 opened = 0; // ms since 1970
        float best = 0.0f, last = 0.0f; // pass scores (0 when never sung through)
        int passes = 0;                 // passes that covered at least half of the song's phrases
    };
    static std::vector<LibraryEntry> getLibrary (const juce::File& root = getCacheRoot());
    // A song from its cache folder, without the original file. `error` is set when it's incomplete.
    static Prepared loadFromCache (const juce::File& folder);
    static constexpr const char* infoFileName = "info-v1.txt";
    static void writeInfo (const juce::File& folder, const LibraryEntry&);
    static bool readInfo (const juce::File& folder, LibraryEntry&);

    struct Options
    {
        bool split = true;
        juce::File cacheRoot = getCacheRoot();
        // Where the stem separator comes from (tests pass their own).
        std::function<stems::Loaded (const std::function<void (stems::LoadPhase)>&, const stems::Progress&)> loadSeparator =
        [] (const std::function<void (stems::LoadPhase)>& onPhase, const stems::Progress& progress) { return stems::loadBest (onPhase, progress); };
    };

    using Progress = std::function<bool (Phase, double)>; // false cancels

    static Prepared prepare (const juce::File& source, const Options&, const Progress&);

    // ~/Library/Application Support/MicFX/Practice (or the platform's equivalent).
    static juce::File getCacheRoot();

    // The cache folder for a file: its contents' SHA-256 (first 20 hex digits), plus
    // "-voice" when it's used as a voice alone.
    static juce::File getCacheFolder (const juce::File& source, bool split, const juce::File& root);

    static constexpr const char* melodyFileName = "melody-v1.txt";
    static constexpr const char* backingFileName = "Backing (no voice).wav";
    static constexpr const char* guideFileName = "Guide voice.wav";

    //==============================================================================
    // Looping a phrase (static parts for the tests).
    static constexpr double loopLeadIn = 1.5, loopTail = 0.6; // seconds around the phrase
    // A take recorded over the song is ended this long after the song's last sound (while the view is open).
    static constexpr double songEndTail = 1.0;

    // One phrase's notes as a song of their own: moved `offset` seconds earlier, played
    // `speed` times as fast and `semitones` higher.
    static analysis::coach::Song cutSong (const analysis::coach::Song&, int phrase, double offset, double speed, double semitones);

    // Phrases first..last (each kept as a phrase of its own), the same way.
    static analysis::coach::Song cutSong (const analysis::coach::Song&, int firstPhrase, int lastPhrase, double offset,
                                          double speed, double semitones);

    // The phrases that start inside a stretch of the song: { first, last }, or { -1, -1 }.
    static std::pair<int, int> getPhrasesIn (const analysis::coach::Song&, double from, double to);

    // Puts a prepared song on the tracks (as "open" does when it's ready). Public for the tests.
    void install (const Prepared&);

    // The song's sections, as found (empty until "sections" has run). Tests may set them.
    const std::vector<analysis::structure::Section>& getSections() const noexcept { return sections; }
    void setSections (std::vector<analysis::structure::Section> s) { sections = std::move (s); sectionsKnown = true; }

    // Sections to and from the cache file's text (a line per section).
    static juce::String sectionsToText (const std::vector<analysis::structure::Section>&);
    static std::vector<analysis::structure::Section> sectionsFromText (const juce::String&);
    static constexpr const char* sectionsFileName = "sections-v1.txt";
    static constexpr const char* lyricsFileName = "lyrics-v1.txt";
    static constexpr const char* labelsFileName = "labels-v1.txt";
    // The melody as edited by hand (see "setMelody"); used instead of melody-v1.txt when it's there.
    static constexpr const char* editedMelodyFileName = "melody-edited-v1.txt";
    static analysis::coach::Song readMelody (const juce::File& folder, const analysis::coach::Song& found);
    // An edited list of notes as a song (sorted, bad ones dropped, phrases found again); `flat` is [start, end, pitch, ...].
    static analysis::coach::Song songFromNotes (const juce::var& flat);
    bool isMelodyEdited() const;

    // A cue for the singer, and where it was put (the label is copied onto it, so it stays when the library changes).
    struct Label
    {
        juce::String id, text, icon, colour; // colour: "#rrggbb"
    };
    struct Annotation
    {
        bool phrase = false; // else a note
        double time = 0.0;   // its start, in the song as it is
        std::vector<Label> labels;
    };
    static std::vector<Label> defaultLabels();
    static juce::String labelsToText (const std::vector<Annotation>&);
    static std::vector<Annotation> labelsFromText (const juce::String&);
    static juce::var describeLabel (const Label&);
    static Label labelFromVar (const juce::var&);
    const std::vector<Annotation>& getAnnotations() const noexcept { return annotations; }
    // The takes recorded over this song (file, place, volume, mute), kept in its folder so
    // they come back whenever the song is opened again.
    static constexpr const char* takesFileName = "takes-v1.txt";

    const analysis::lyrics::Lyrics& getLyrics() const noexcept { return lyrics; }
    void setLyrics (const juce::String& text); // as the "lyrics" action
    // A time of the song as it is, in the song as it plays now (speed change, loop), and back.
    double toPlayingTime (double originalSeconds) const;
    double toOriginalTime (double playingSeconds) const;

    struct LoopAudio
    {
        juce::AudioBuffer<float> backing, guide; // empty when there was none
        bool cancelled = false;
    };

    // `from`..`to` seconds of the backing and the guide (either may be null), stretched and
    // transposed. The guide keeps its formants, so the voice keeps its character.
    static LoopAudio renderLoop (const juce::AudioBuffer<float>* backing, const juce::AudioBuffer<float>* guide, double sampleRate,
                                 double from, double to, double speed, double semitones,
                                 const std::function<bool()>& shouldContinue = {});

    // { score, pitch, timing, steady, lean, timingSeconds, scored, total, weak: [i], phrases: [...] }:
    // the pass so far (or the last loop pass).
    juce::var describeReport() const;

    // Remembers a finished pass in the song's library entry (best and last score, how many passes). A pass counts
    // when at least half of the phrases were sung. Public for the tests.
    void recordPass();

    bool isLooping() const noexcept { return loop.active; }

    // The whole song's key and speed as heard now (1 and 0 when it plays as it is), and
    // whether a change is still on its way (not heard yet) or still filling in.
    double getSpeed() const noexcept { return shift.speed; }
    double getSemitones() const noexcept { return shift.semitones; }
    bool isShiftPending() const noexcept { return pending.render != nullptr || shiftLoad != nullptr; }
    bool isShiftRendering() const noexcept { return shift.render != nullptr || isShiftPending(); }

    // Where the copies of the song in other keys and speeds are kept, and how many.
    static constexpr const char* shiftFolderName = "Key and speed";
    static constexpr int maxShiftsKept = 3;
    static juce::File getShiftFile (const juce::File& songFolder, double speed, double semitones, bool voice);

    //==============================================================================
    // Live scoring, exposed for the tests.
    const analysis::coach::Song& getSong() const noexcept { return song; }
    const analysis::coach::Song& getBaseSong() const noexcept { return baseSong; } // the whole song as it is
    const juce::String& getSongName() const noexcept { return songName; }
    void setSong (analysis::coach::Song);
    // Pitch frames in song time, as tick() adds them while the song plays, then scores
    // every note and phrase that has ended by `songTime`.
    void addFrames (const std::vector<analysis::coach::Frame>&, double songTime);
    // The transport jumped: what was sung from `songTime` on is forgotten and scored again.
    void restartFrom (double songTime);
    const std::vector<analysis::coach::NoteScore>& getNoteScores() const noexcept { return noteScores; }
    const std::vector<analysis::coach::PhraseScore>& getPhraseScores() const noexcept { return phraseScores; }
    float getPassScore() const;

private:
    struct Job;
    struct LoopJob;
    struct SectionsJob;
    struct ReviewJob;

    juce::var describeTakes() const;
    void startReview (int trackId);
    juce::var describeReview (const ReviewJob&) const;

    void startSpeed (double speed, double semitones);
    void startQuality();
    void tickShift();
    void swapShift();
    void applyMutes();
    double getOriginalTime() const;      // where the playhead is, in the song as it is
    juce::var describeShift() const;
    double getSongSeconds() const;
    juce::var describeLyrics() const;
    juce::var describeAnnotations() const;
    juce::var describeLabelLibrary() const;
    void saveAnnotations();
    void useMelody (analysis::coach::Song);
    void annotate (bool phrase, double originalTime, std::vector<Label>);
    void saveLyrics();
    void startLoop (int phrase, double speed, double semitones);
    void startSectionLoop (int section, double speed, double semitones);
    void startRangeLoop (int firstPhrase, int lastPhrase, int section, double from, double to, double speed, double semitones);
    void findSections();
    juce::var describeSections() const;
    void finishLoop (LoopJob&);
    void endLoop (bool restoreTracks = true);

    void start (const juce::File&, bool split);
    void applyGuideLevel();
    juce::var describeSong() const;
    juce::var describeScores (bool all) const;
    juce::var describeJob() const;

    PluginProcessor& processor;
    juce::PropertiesFile& settings;
    Emit emit;
    std::function<juce::int64()> deviceLatency;

    std::shared_ptr<Job> job;
    std::unique_ptr<juce::FileChooser> chooser;

    // The song being practised.
    analysis::coach::Song song;     // the target now (a loop's own while looping)
    analysis::coach::Song baseSong; // the whole song
    juce::String songName, songKey;
    juce::File source, guideFile, backingFile;
    juce::File songFolder; // its cache folder
    analysis::lyrics::Lyrics lyrics; // in the song as it is
    std::vector<Annotation> annotations; // in the song as it is
    float guideLevel = 0.35f;
    float backingLevel = 1.0f; // the music under you (the song without its voice)
    double visualSyncMs = 0.0; // the notes' picture against the sound
    juce::String takesSeen;     // the takes as last written (or read)
    bool takesReady = false;    // the song's own takes have loaded: from now on changes are written
    bool guidePending = false; // the guide track hasn't loaded yet: set its level when it does
    bool viewOpen = false;

    // This pass.
    std::vector<analysis::coach::Frame> sung;
    std::vector<analysis::coach::NoteScore> noteScores;
    std::vector<analysis::coach::PhraseScore> phraseScores;
    int nextNote = 0, nextPhrase = 0;  // the first not scored yet
    std::vector<int> changedNotes, changedPhrases; // since the last "practiceScore" event
    bool scoresReset = false;
    double lastSongTime = 0.0;
    double lastPosition = -1.0;
    bool wasPlaying = false;

    // Looping a phrase.
    struct Loop
    {
        bool active = false;
        int phrase = -1;                  // the first phrase looped
        int lastPhrase = -1, section = -1;  // the last one; the section looped (-1: a phrase)
        double speed = 1.0, semitones = 0.0;
        double from = 0.0, to = 0.0;      // in the song
        int backingId = -1, guideId = -1; // rendered tracks (-1: looping the song's own tracks)
        std::vector<std::pair<int, bool>> muted; // the song's tracks muted meanwhile, and how they were
    } loop;
    std::shared_ptr<LoopJob> loopJob;

    // The whole song in another key or at another speed: what's heard, and a change on its way.
    struct Shift
    {
        double speed = 1.0, semitones = 0.0;
        int backingId = -1, guideId = -1;        // its tracks (-1: none)
        std::shared_ptr<KeySpeedRender> render;  // still filling them in (null: done, or loaded)
        bool live = false;                       // the song's own tracks play through the live stretcher
        bool isActive() const noexcept { return live || backingId >= 0 || guideId >= 0; }
    } shift, pending;
    struct ShiftLoad;
    std::shared_ptr<ShiftLoad> shiftLoad; // a copy kept from before, loading
    juce::ThreadPool saver { juce::ThreadPoolOptions{}.withThreadName ("MicFX key and speed saver").withNumberOfThreads (1) };
    void dropShift (Shift&);
    void saveShift();
    void restoreTakes();
    void saveTakesIfChanged();
    juce::String takesSignature() const;

    // The song's sections.
    std::vector<analysis::structure::Section> sections;
    bool sectionsKnown = false;
    std::shared_ptr<SectionsJob> sectionsJob;
    std::shared_ptr<ReviewJob> reviewJob;
    // The key and speed a take was recorded at (by file), kept in takes-v1.txt: the notes it is scored against.
    mutable std::map<juce::String, std::pair<double, double>> takeShifts;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (Practice)
};
