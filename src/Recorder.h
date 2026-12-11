#pragma once

#include <juce_audio_formats/juce_audio_formats.h>

// Records the processed output (and optionally the dry mic input) to 24-bit WAV files.
//
// start() and stop() run on the message thread. write() runs on the audio thread and is
// real-time safe: it only pushes into the lock-free FIFOs of juce::AudioFormatWriter::
// ThreadedWriter, whose background thread does the disk I/O. The audio thread never
// waits: while start()/stop() are swapping writers it skips the block instead.
class Recorder
{
public:
    struct Take
    {
        juce::File file;    // processed output
        juce::File dryFile; // dry mic input; empty unless requested
        double seconds = 0.0;
        juce::int64 timelineStart = 0; // multitrack position of the first recorded sample
        bool droppedAudio = false; // the disk couldn't keep up and some audio was lost
        bool interrupted = false;  // it ended by itself when the timeline stopped or jumped
    };

    Recorder();
    ~Recorder();

    // Message thread. Stops (and saves) any recording in progress first.
    void prepare (double sampleRate, int numOutputChannels);

    // Message thread. Creates the folder if needed. Returns an error message, or an
    // empty string on success.
    // `label`, when given, goes at the end of the file name (which input it is).
    juce::String start (const juce::File& folder, bool includeDry, const juce::String& label = {});

    // Message thread. Flushes and closes the files and returns them. When nothing is
    // recording, returns the last take (e.g. one that prepare() stopped).
    Take stop();

    // Audio thread. `output` has the channel count passed to prepare(); `dry` is mono
    // and may be null when no dry file is being written. `timelinePosition` is where
    // this block sits on the multitrack timeline; the first one is kept with the take.
    //
    // `transportPlaying`: whether the timeline is rolling. Once it has rolled, a take ends
    // by itself when the timeline stops or jumps (a seek, a loop closing): what came after
    // wouldn't line up with the music any more. wasInterrupted() then says so, and the
    // message thread calls stop() to close the files.
    void write (const float* const* output, const float* dry, int numSamples,
                juce::int64 timelinePosition = 0, bool transportPlaying = false) noexcept;

    // The take ended by itself (see write()); stop() is still to be called.
    bool wasInterrupted() const noexcept  { return interrupted.load(); }

    // Message thread. The most recent finished take (empty file if there's none yet).
    const Take& getLastTake() const noexcept { return last; }

    bool isRecording() const noexcept     { return recording.load(); }
    double getSeconds() const noexcept;

    static juce::File getDefaultFolder();

private:
    using Writer = juce::AudioFormatWriter::ThreadedWriter;

    std::unique_ptr<Writer> createWriter (const juce::File&, int numChannels, juce::String& error);

    juce::TimeSliceThread thread { "MicFX recorder" };
    juce::SpinLock writerLock; // guards the two writer pointers below
    std::unique_ptr<Writer> outputWriter, dryWriter;

    double sampleRate = 48000.0;
    int numChannels = 2;

    std::atomic<bool> recording { false };
    std::atomic<juce::int64> samplesWritten { 0 };
    std::atomic<bool> dropped { false };
    std::atomic<juce::int64> firstPosition { 0 };
    std::atomic<bool> interrupted { false };
    bool rolled = false;            // audio thread: the timeline has played during this take
    juce::int64 nextPosition = 0;   // audio thread: where the next block should sit

    Take current, last;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (Recorder)
};
