/*
  ==============================================================================

    This file contains the basic framework code for a JUCE plugin processor.

  ==============================================================================
*/

#pragma once

#include <JuceHeader.h>
#include "SineGenerator.h"
#include "InputProcessor.h"

enum DrumType {
    kick,
    snare,
    hat
};

/** A SamplerSound that remembers the drum note it was loaded for.

    juce::SamplerSound keeps its root note private and the Synthesiser only
    exposes sounds by position, which reshuffles every time a sample is replaced
    (removeSound then addSound appends to the end). Tagging each sound lets the
    offline renderer look a drum up directly instead of trusting that order.
*/
class DrumSamplerSound : public juce::SamplerSound
{
public:
    DrumSamplerSound (const juce::String& name,
                      juce::AudioFormatReader& source,
                      const juce::BigInteger& midiNotes,
                      int midiNoteForNormalPitch,
                      double attackTimeSecs,
                      double releaseTimeSecs,
                      double maxSampleLengthSeconds)
        : juce::SamplerSound (name, source, midiNotes, midiNoteForNormalPitch,
                              attackTimeSecs, releaseTimeSecs, maxSampleLengthSeconds),
          midiNote (midiNoteForNormalPitch),
          sourceRate (source.sampleRate)
    {
    }

    int getMidiNote() const noexcept { return midiNote; }

    /** The rate the sample was read at. SamplerSound keeps this private, and
        saving the plugin's state needs it to write the sample back out at the
        rate it will be read in again.
    */
    double getSourceSampleRate() const noexcept { return sourceRate; }

    using Ptr = juce::ReferenceCountedObjectPtr<DrumSamplerSound>;

private:
    const int midiNote;
    const double sourceRate;
};

/** Which audio the preview speakers play back. */
enum class PreviewSource {
    input,   // the hits captured from the mic
    output   // the reconstructed drum loop
};

//==============================================================================
/** Records how long every processBlock call took, and writes the lot to a CSV.

    The audio thread does nothing but stamp a clock and drop a fixed-size record
    into a preallocated lock-free queue - no allocation, no locks, no file I/O,
    so the measurement does not disturb what it is measuring. A timer on the
    message thread drains the queue to disk four times a second.
*/
class BlockTimingLog  : private juce::Timer
{
public:
    /** Flip to false to compile the logging out of a shipping build. */
    static constexpr bool enabled = false;

    BlockTimingLog();
    ~BlockTimingLog() override;

    /** Opens a fresh CSV and sizes the queue. Message or setup thread. */
    void start (double sampleRate, int blockSize);
    void stop();

    /** Where the rows are written. */
    static juce::File getFile();

    /** Times one processBlock call and files the result as it goes out of scope. */
    struct ScopedBlock
    {
        ScopedBlock (BlockTimingLog& ownerToUse, int numSamplesInBlock) noexcept
            : owner (ownerToUse), numSamples (numSamplesInBlock),
              startTicks (juce::Time::getHighResolutionTicks())
        {
        }

        ~ScopedBlock() noexcept
        {
            owner.record (numSamples, juce::Time::getHighResolutionTicks() - startTicks, recording);
        }

        /** Set inside the block once it is known, so the CSV says whether the
            take was running for that block.
        */
        bool recording = false;

    private:
        BlockTimingLog& owner;
        const int numSamples;
        const juce::int64 startTicks;

        JUCE_DECLARE_NON_COPYABLE (ScopedBlock)
    };

    /** The rolling average load, for anything that wants to display it. */
    juce::AudioProcessLoadMeasurer measurer;

private:
    void record (int numSamples, juce::int64 ticks, bool recording) noexcept;   // audio thread
    void timerCallback() override;                                              // message thread
    void drain();

    struct Entry
    {
        juce::int64 index;
        juce::int64 samplePos;
        int numSamples;
        float millis;
        float averageLoadPercent;
        bool recording;
    };

    // A second and a half of blocks at 64 samples, far more than the 250ms
    // between drains needs, so the queue never fills in normal use.
    static constexpr int capacity = 8192;

    juce::AbstractFifo fifo { capacity };
    std::vector<Entry> queue;

    std::ofstream out;
    double sampleRate = 0.0;

    std::atomic<bool> running { false };
    std::atomic<int> dropped { 0 };

    // Audio thread only.
    juce::int64 blockIndex = 0;
    juce::int64 samplePos = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (BlockTimingLog)
};

//==============================================================================
/**
*/
class HackBrownAudioProcessor  : public juce::AudioProcessor,
                                 private juce::AsyncUpdater
{
public:
    //==============================================================================
    HackBrownAudioProcessor();
    ~HackBrownAudioProcessor() override;

    //==============================================================================
    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    void makeTestRender();
    void buildDrumBuffer();

   #ifndef JucePlugin_PreferredChannelConfigurations
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
   #endif

    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    //==============================================================================
    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override;

    //==============================================================================
    const juce::String getName() const override;

    bool acceptsMidi() const override;
    bool producesMidi() const override;
    bool isMidiEffect() const override;
    double getTailLengthSeconds() const override;

    //==============================================================================
    int getNumPrograms() override;
    int getCurrentProgram() override;
    void setCurrentProgram (int index) override;
    const juce::String getProgramName (int index) override;
    void changeProgramName (int index, const juce::String& newName) override;

    //==============================================================================
    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;
    
    /** The sound currently loaded for a drum note, or nullptr if there is none. */
    DrumSamplerSound::Ptr getSoundForNote (int midiNote) const;

    void loadSampleFromFile (const juce::File& file, int midiNote);
    std::unique_ptr<juce::AudioFormatReader> createReaderForFile (const juce::File& file);
    void processUploadedLoop(const juce::File& file);
    
    void reconstructLoopFromHits();

    /** Runs the classifier over the hits already stored, then rebuilds the loop
        from the labels that come back. Each hit is labelled once, as it closes,
        so a change that only affects the decision - the per-class bias from the
        Prefer sliders - needs this rather than reconstructLoopFromHits, which
        rebuilds from the labels it already has. Nothing is detected again.
    */
    void reclassifyStoredHits();
    void getLongestSampleLengthInSamples();

    /** State that belongs to the editor but has to live here. A host destroys
        the editor every time its window is closed and builds a fresh one when
        it is reopened, so anything the editor alone remembers is gone when it
        comes back - which is why the loaded samples and the rendered loop
        survive a close and the settings used not to. The vectors are empty
        until an editor has saved into them once.
    */
    struct EditorState
    {
        std::vector<char> checkedBoxes;    // the settings page's checkboxes
        std::vector<float> sliderValues;   // its sliders, as knob positions
        int openPage = 0;                  // -1 settings, 0 main, +1 about
        float aboutScroll = 0.0f;          // how far the about page was dragged
    };

    EditorState editorState;

    /** The plugin's state is versioned, so a file written by an older build is
        recognised and declined rather than read as nonsense.
    */
    static constexpr int stateMagic = 0x464d5244;   // 'DRMF', little-endian
    static constexpr int stateVersion = 1;

    /** The classified hits with their final timing: the analysis result from
        inputProcessor.classifiedHits, copied, with quantisation applied to
        onsetSample. Both the renderer and the MIDI export take their timing
        from here, so the .wav and the .mid always agree. The originals are
        never modified, so the grid can be changed or switched off again.
    */
    std::vector<ClassifiedHit> getTimedHits() const;

    /** Starts playback of either the captured input or the rendered drum loop. */
    void startPreview (PreviewSource source);

    /** The reconstructed drum loop, as built by reconstructLoopFromHits(). */
    const juce::AudioBuffer<float>& getRenderedLoop() const noexcept { return renderedDrumBuffer; }

    std::atomic<bool> recordingEnabled { false };
    std::atomic<bool> recordingStarted { false };

    /** When true, every hit is fired at the drum synth the instant it is
        classified, so the take is monitored as drums while it is still being
        played. When false the hits are only collected, and the loop is built
        from them afterwards as it always was.

        The flag changes nothing about what is captured, classified or stored -
        a take sounds the same in the rendered loop either way. It only decides
        whether the output bus carries the samples live during the take.

        Read on the audio thread every block, so it can be set from anywhere.
    */
    std::atomic<bool> livePlayEnabled { false };
    std::atomic<bool> isPlaybackOn { false };
    juce::AudioBuffer<float> renderedTestBuffer;
    InputProcessor inputProcessor;
    float playbackSpeed = 1;
    std::map<DrumType, int> drumMidiMap;

    // Which drums the rendered loop replaces with samples. An unchecked drum
    // keeps its original audio in place, faded at both ends so the splice into
    // the rendered loop does not click. Read on the message thread at render.
    bool replaceKick = true;
    bool replaceSnare = true;
    bool replaceHat = true;

    bool shouldReplaceNote (int midiNote) const;

    // Quantisation, as set from the settings page and read by getTimedHits().
    // Already in real units - the page converts from its knob positions - so
    // the timing code never sees a slider. Message thread only.
    enum class BpmSource { selected, host, file };

    bool      quantizeEnabled  = false;
    BpmSource bpmSource        = BpmSource::host;
    double    quantizeBpm      = 120.0;         // the "Select BPM" slider
    double    quantizeDivision = 1.0 / 16.0;    // grid step as a fraction of a whole note
    double    swingAmount      = 0.0;           // 0 straight .. 1 full swing

    /** The tempo read from the uploaded loop's filename, or 0 if it had none.
        Set by processUploadedLoop; a live take clears it.
    */
    double fileBpm = 0.0;

    /** The host's tempo, refreshed from the play head on every block, or 0
        where there is none - the standalone app, or a host that reports no
        tempo. Written on the audio thread, read at render.
    */
    std::atomic<double> hostBpm { 0.0 };

    /** The tempo the grid actually uses, resolved from bpmSource. A source
        with nothing to offer - a file with no tempo in its name, or the host
        outside a DAW - falls back to the selected BPM.
    */
    double effectiveQuantizeBpm() const;

    /** Reads a tempo out of a filename: a run of two or three digits, bounded
        by non-digits, in the range the grid accepts. If several qualify, the
        one written before "bpm" (any case, with or without a separator) wins;
        otherwise the first. Returns 0 when there is none.
    */
    static double bpmFromFileName (const juce::String& fileName);

    // Quantised hits closer together than this are merged into the earlier one.
    static constexpr double minHitSpacingSeconds = 0.05;

    /** Onset sensitivity from the settings page, 0 (fewest onsets) to 1 (most).
        Atomic because reset() applies it to the detector on the audio thread
        at the start of a take; 0.5 is the detector's tuned absolute threshold.
    */
    std::atomic<float> sensitivity { 0.5f };

    /** Runs onset detection and classification again over the captured input
        - the last take or upload - so a new sensitivity applies to it without
        recording again. Does nothing during a take or with nothing captured.
    */
    void reanalyseCapturedInput();

    /** Declick ramps around every splice in the rendered loop.

        A hit kept at its own audio is faded at both ends, because it is cut
        out of a continuous take and lands against material it was never
        joined to. A replaced hit is faded out at the end of its sample for
        the same reason, but never faded in: the first milliseconds of a drum
        sample are its transient, and ramping them is what makes a replaced
        kick sound soft.

        The fade in is kept inside InputProcessor::totalDelay - the cushion of
        pre-onset audio every stored hit begins with - so that it ramps across
        the silence before the hit rather than across its attack.
    */
    static constexpr double unreplacedHitFadeInSeconds  = 0.008;
    static constexpr double unreplacedHitFadeOutSeconds = 0.010;
    static constexpr double replacedHitFadeOutSeconds   = 0.010;

    /** Two kept hits this close are played as one unbroken block: the gap
        between them is filled from the original recording and the fade out of
        the first and into the second are dropped. Hits that near each other
        are one phrase rather than two events, and ramping twice across the
        few milliseconds between them is audible as a gap that was not there.
    */
    static constexpr double keptHitStitchSeconds = 0.100;

    /** How much of the recording before the first hit the render opens with,
        when that hit is kept at its own audio rather than replaced.

        A detected onset sits a little way into the attack - the transient has
        to build before it can cross a threshold and be found at all - so a
        render that began exactly at the first onset opened on a hit with its
        front clipped off. Bounded, so that dead air before the take started
        is still trimmed; a replaced first hit gets none of it, because its
        sample's transient belongs at the top of the loop.
    */
    static constexpr double startLeadInSeconds = 0.050;
private:
    void reset();

    /** Sets the onset detector's absolute threshold from `sensitivity`. */
    void applySensitivity();

    /** Fills analysisInput with `monoSource` brought to analysisSampleRateHz.

        `numSamples` of mono audio at `sourceRate`. Message thread only: it
        resamples, so it allocates. Anything past the buffer's cap is dropped,
        as it is for the capture itself.
    */
    void installAnalysisInput (const juce::AudioBuffer<float>& monoSource,
                               int numSamples, double sourceRate);

    /** Moves a take read from the plugin's state into capturedInput, once that
        has been sized. setStateInformation can run either side of
        prepareToPlay, so this is called from both and does nothing twice.
    */
    void applyRestoredInput();

    /** Writes `source` into capturedInput and rebuilds the mono analysisInput
        from it, clamped to the room prepareToPlay allocated. False if there is
        nowhere to put it, or nothing to put there.
    */
    bool installCapturedInput (const juce::AudioBuffer<float>& source);

    /** Feeds `numSamples` of mono audio through onset detection and hit
        extraction in block-sized chunks, then flushes the last hit.
    */
    void runDetection (const float* data, int numSamples);
    void analyzeLoadedDrumLoop (const juce::AudioBuffer<float>& loopBuffer);
    void classifyAudioBlock (int channel, const float* inputData, int numSamples);
    void recordAudio(juce::AudioBuffer<float>& buffer);
    void playAudio(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages);

    /** Brings liveHitsPlayed up to the number of hits classified so far, and
        starts a drum synth voice for each one it passes when `play` is set.

        The counter is advanced either way, so switching live play on in the
        middle of a take starts from the next hit rather than firing every hit
        recorded up to that point at once.

        Audio thread, inside a take.
    */
    void triggerNewlyClassifiedHits (bool play);
    
    juce::dsp::BallisticsFilter<float> envelopeFollower;
    SineGenerator sineGenerator;

    double currentSampleRate = 44100.0;

    juce::Synthesiser drumSynth;

    /** The sounds in drumSynth, keyed by their note, so the renderer can pick a
        drum in constant time regardless of the order they sit in the synth.
        Kept in step with drumSynth by loadSampleFromReader and prepareToPlay.
    */
    std::map<int, DrumSamplerSound::Ptr> drumSoundsByNote;

    int numSamplesLongestSound = 0; // Length of longest drumSynth sound in samples
    juce::AudioFormatManager formatManager;
    
    void loadSampleFromReader (std::unique_ptr<juce::AudioFormatReader> reader,
                               const juce::String& sampleName,
                               int midiNote);
    void loadSampleFromBinaryData (const juce::String& name,
                               const void* data,
                               int dataSize,
                               int midiNote);


    // Offline event type (absolute time)
    struct DrumEventAbs
    {
        int sampleIndex;   // absolute sample index in rendered timeline
        int midiNote;      // 36 kick, 38 snare, 42 hat...
        float velocity01;  // 0..1
        int hitIndex = -1; // into inputProcessor.storedHits, for keeping the original audio
        bool filterOn = false;     // Determines whether to apply formant-accentuating bell filter
        float centerFreq = 1000;  // Filter centre freq
    };

    // Offline render
    juce::AudioBuffer<float> renderDrumLoopOffline (const std::vector<DrumEventAbs>& events,
                                                    double sampleRate,
                                                    int outputNumSamples);

    static constexpr int fftOrder = 11;
    static constexpr int fftWindowSize = 1 << fftOrder;
    static constexpr int fftHopSize = 256;
    static constexpr int bufferMask = (1 << fftOrder) - 1;
    
    int currSampleInFile = 0;
    float fifoBuffer[fftWindowSize] = {};
    bool isFifoFilled = false;
    int fifoIndex = 0;
    int samplesAccumulated = 0;
    
    ComplexOdf complexOnsetDetector { fftOrder, currentSampleRate }; // Order 10 = size 1024
    static constexpr float statisticalRatioThreshold = 1.5f; // Adjust this threshold to taste
    static constexpr float statisticalAbsoluteThreshold = 3000.0f; // Adjust this threshold to taste
    // The sensitivity slider's range for the absolute threshold: its far left
    // raises it to the max, its far right lowers it to the min, and its centre
    // is the tuned value above.
    static constexpr float statisticalAbsoluteThresholdMin = 500.0f;
    static constexpr float statisticalAbsoluteThresholdMax = 100000.0f;
    static constexpr int baseMeanLength = 1; // Adjust this threshold to taste
    static constexpr int mediumHistoryMeanLength = 6; // Adjust this threshold to taste
    static constexpr int longHistoryMeanLength = 20; // Adjust this threshold to taste
    StatisticalOnsetDetector statisticalDetector { statisticalRatioThreshold, statisticalAbsoluteThreshold, baseMeanLength, mediumHistoryMeanLength, longHistoryMeanLength };
    
    // Rendered playback state
    juce::AudioBuffer<float> renderedDrumBuffer;
    juce::AudioBuffer<float> inputPreviewBuffer;   // snapshot handed to playAudio for an input preview
    std::atomic<bool> previewingInput { false };

    // The raw input exactly as it arrived - a live take or an uploaded loop - so
    // the input preview replays what was actually heard rather than the extracted
    // hits. Sized once in prepareToPlay: the audio thread appends into it and
    // must never allocate, so anything past the cap is dropped.
    static constexpr double maxCapturedInputSeconds = 60.0;
    juce::AudioBuffer<float> capturedInput;
    std::atomic<int> capturedInputLength { 0 };

    /** The rate every onset and every feature is measured at, whatever the
        session is running at.

        The detector's window and hop are fixed counts of samples, so at the
        session's rate they stood for a different stretch of time in every
        session - 46.4 ms at 44.1 kHz, 42.7 at 48, 21.3 at 96 - and every
        threshold tuned by ear against the first of those meant something else
        in the other two. Nothing could be scaled to fix it either: the
        transform only takes powers of two, so no order gives the same duration
        at 44.1 and 48. Fixing the rate the analysis runs at is what makes the
        window, the hop, the tuned sample counts and the classifier's fitted
        distributions all mean one thing again.

        This is the rate the classifier was fitted at, so it is the one the
        analysis is brought to rather than an arbitrary choice.
    */
    static constexpr double analysisSampleRateHz = 44100.0;

    /** The same take, mono, exactly as the detector has always been fed it:
        channel 0 of a live take, and the averaged channels of an uploaded
        loop. capturedInput now keeps the original's channels for playback and
        for the bed, so this holds the analysis signal separately rather than
        letting a re-analysis see a different signal from the first pass.
        Held at analysisSampleRateHz rather than at the session's rate, so the
        detector and the classifier see the same signal in every session. It
        therefore has its own length: capturedInput covers the same audio in a
        different number of samples.
    */
    juce::AudioBuffer<float> analysisInput;
    std::atomic<int> analysisInputLength { 0 };

    /** Analysis samples to output samples.

        Onsets and hit lengths are counted at analysisSampleRateHz; capturedInput,
        the render and everything the user hears are at the session's rate. This
        is the factor between the two, and 1 when the session is at 44.1 kHz.
    */
    double analysisToOutput() const noexcept
    {
        return currentSampleRate > 0.0 ? currentSampleRate / analysisSampleRateHz : 1.0;
    }

    /** `analysisSamples` as a count of output samples. */
    int toOutputSamples (int analysisSamples) const noexcept
    {
        return (int) std::llround ((double) analysisSamples * analysisToOutput());
    }

    /** How many channels the capture, the preview and the render carry.

        The analysis is mono and stays mono - onset detection and
        classification see exactly what they always did - but everything that
        is played or written out keeps both channels, so an uploaded stereo
        loop and a stereo drum sample are not flattened on the way through.
    */
    static constexpr int renderChannels = 2;

    /** One block of input summed to mono, which is what the onset detector is
        fed and what is kept for a re-analysis. Sized in prepareToPlay so that
        mixing it costs the audio thread nothing but the add.
    */
    juce::AudioBuffer<float> monoInputScratch;

    // A take read back from the plugin's state, held until prepareToPlay has
    // sized capturedInput for it. Empty at every other moment.
    juce::AudioBuffer<float> restoredInput;

    /** The rate that take was recorded at, which is not necessarily the one the
        session is running at now.
    */
    double restoredInputSampleRate = 0.0;

    /** Set when a take came in at a rate other than the current one, so that
        prepareToPlay knows the hits saved alongside it are counted in samples
        of the wrong size and detects the take again.
    */
    bool restoredTakeWasConverted = false;

    /** Detecting a converted take again, once the host has finished loading.

        Doing it inline would run a full detection and render inside
        setStateInformation or prepareToPlay - the two calls a host makes while
        it is opening a project, and both of which it expects to return
        promptly. A minute-long take is enough work there for a host to decide
        the plugin has failed to open.
    */
    void handleAsyncUpdate() override;
    bool wasRecording = false;   // audio thread only; detects the start of a take

    // How many of inputProcessor.classifiedHits have already been played live,
    // and the loudest hit of the take so far. Audio thread only; reset() clears
    // both, because the hits they refer to are cleared with it.
    int liveHitsPlayed = 0;
    float livePeakRms = 0.0f;

    // Always empty. juce::Synthesiser::renderNextBlock wants a MIDI buffer, and
    // the live hits arrive through noteOn rather than as MIDI, so nothing is
    // ever put in this one - holding it as a member means the audio thread
    // never has to build one.
    juce::MidiBuffer liveNoMidi;

    BlockTimingLog blockTimingLog;
    int renderedReadPos = 0;
    bool isPlayingRendered = false;
    
    // Filter
    juce::dsp::IIR::Filter<float> bellFilter;
    
    std::ofstream logFile;
    juce::File file = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory)
                .getChildFile("ODFAnalysis/ODFValues_new.txt");
    
    bool playprint = true;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (HackBrownAudioProcessor)
};
