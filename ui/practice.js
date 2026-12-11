// The Practice view (Live mode): sing along to any song and see how close you get.
//
// The engine is src/Practice.* (the song's melody from its vocal stem, scoring) with the
// processor's PitchTap (your pitch before the effects). The page talks to it through the
// "practice" native function and hears back on three events:
//   "practice"      a song is being prepared, is ready, or failed
//   "practicePitch" { time, playing, midi, frames: [t, midi, ...], chord (the backing's, "" when none) } about 30 times a second
//   "practiceScore" { reset, from, notes: [...], phrases: [...], pass } as notes and phrases end
//   "practiceReport" the pass report, when the song stops after some singing
// The song plays on the Live tracks, so the transport at the bottom drives it.
import * as Juce from "./juce/index.js";
import { clamp, formatDuration, html } from "./widgets.js";
import { TakeReview } from "./practicereview.js";
import { LabelTools } from "./practicelabels.js";
import { NoteEditor } from "./practicenotes.js";

const practice = Juce.getNativeFunction("practice");
const transport = Juce.getNativeFunction("transport");

const NOTE_NAMES = ["C", "C♯", "D", "E♭", "E", "F", "F♯", "G", "A♭", "A", "B♭", "B"];
const noteName = (midi) => `${NOTE_NAMES[((Math.round(midi) % 12) + 12) % 12]}${Math.floor(Math.round(midi) / 12) - 1}`;

const IN_TUNE = 25;   // cents: green
const CLOSE = 60;     // cents: amber
const SECONDS_SHOWN = 9;
const PLAYHEAD = 0.28; // where "now" sits across the lane
const TRAIL_SECONDS = 12;
const BIG_JUMP = 4; // semitones from the original: the live change starts to lose the voice's character
const KEY_CHANGED = 0.004; // semitones: any key change (a few cents count) can have the better-sounding copy

const SPEEDS = [0.5, 0.6, 0.7, 0.75, 0.8, 0.9, 1, 1.1, 1.25, 1.5];
const nearestSpeed = (speed) => SPEEDS.reduce((a, b) => (Math.abs(b - speed) < Math.abs(a - speed) ? b : a));

const PHASES = {
  reading: "Reading the song…",
  downloading: "Downloading the separation model (once, about 84 MB)…",
  loading: "Loading the separation model…",
  splitting: "Taking the voice out of the song…",
  listening: "Listening to the melody…",
};

const PHASE_SHORT = { reading: "Read the song", loading: "Load the separation model", splitting: "Take the voice out", listening: "Listen to the melody" };

// "75% speed", "+2 st" for a key and speed change (nothing for the original).
export const describeShift = (shift) => {
  const parts = [];
  if (!shift) return parts;
  if (Math.abs(shift.speed - 1) > 0.001) parts.push(`${Math.round(shift.speed * 100)}% speed`);
  if (Math.abs(shift.semitones) > 0.004) parts.push(`${shift.semitones > 0 ? "+" : "−"}${Math.abs(shift.semitones).toFixed(2).replace(/\.?0+$/, "")} st`);
  return parts;
};

// "A minor" moved by semitones (whole ones; a few cents leave the name alone).
const KEY_NAMES = ["C", "C♯", "D", "E♭", "E", "F", "F♯", "G", "A♭", "A", "B♭", "B"];
const KEY_ALIASES = { "C#": 1, "Db": 1, "D♭": 1, "D#": 3, "Eb": 3, "D♯": 3, "F#": 6, "Gb": 6, "G♭": 6, "G#": 8, "Ab": 8, "G♯": 8, "A#": 10, "Bb": 10, "A♯": 10 };
export const transposeKey = (key, semitones) => {
  const match = /^([A-G][#♯b♭]?)\s*(.*)$/.exec(key ?? "");
  if (!match) return key;
  const index = KEY_NAMES.indexOf(match[1]) >= 0 ? KEY_NAMES.indexOf(match[1]) : KEY_ALIASES[match[1]] ?? KEY_NAMES.indexOf(match[1][0]);
  const moved = ((index + Math.round(semitones)) % 12 + 12) % 12;
  return `${KEY_NAMES[moved]}${match[2] ? ` ${match[2]}` : ""}`;
};

// Score colours, shared with the CSS.
export const scoreClass = (score) => (score >= 80 ? "is-good" : score >= 55 ? "is-close" : "is-off");

// `sung` moved by whole octaves to the nearest one to `target`.
export const foldToOctave = (sung, target) => (sung > 0 && target > 0 ? sung - 12 * Math.round((sung - target) / 12) : sung);

const backend0 = window.__JUCE__.backend;
const setTrack = Juce.getNativeFunction("setTrack");
const removeTrack = Juce.getNativeFunction("removeTrack");
const typing = (event) => /^(INPUT|SELECT|TEXTAREA)$/.test(event.target?.tagName ?? "") && event.target.type !== "range" && event.target.type !== "checkbox";

export class PracticeView {
  constructor({ section, toggle, workspace, recorder }) {
    this.recorder = recorder; // the Live recorder bar (its Record button is hidden while Practice shows)
    this.section = section;
    this.toggle = toggle;
    this.workspace = workspace;
    this.song = null;          // { name, notes: [{ start, end, pitch, phrase }], phrases: [{ start, end }], lowest, highest }
    this.noteScores = new Map();
    this.phraseScores = new Map();
    this.trail = [];           // [{ time, midi }]
    this.clock = { time: 0, playing: false, at: performance.now() };
    this.midiNow = 0;
    this.pass = 0;
    this.open = false;

    this.build();
    this.review = new TakeReview({
      practice, section, noteName, foldToOctave, scoreClass,
      now: () => this.now(), isPlaying: () => this.clock.playing,
      goTo: (seconds) => this.goTo(seconds), loopPhrase: (i) => this.loopPhrase(i),
    });

    this.labels = new LabelTools({
      practice, section, stage: this.stage, getSong: () => this.song, now: () => this.now(),
      secondsShown: SECONDS_SHOWN, playhead: PLAYHEAD, layout: () => this.lastLayout,
    });
    this.noteEditor = new NoteEditor({
      practice, transport, section, noteName, now: () => this.now(), isPlaying: () => this.clock.playing,
      goTo: (seconds) => this.goTo(seconds), getSong: () => this.song, say: (text, isError) => this.setMessage(text, isError),
      isNeutral: () => {
        const shift = this.song?.shift;
        return !this.song?.loop && (!shift || (Math.abs(shift.speed - 1) < 0.001 && Math.abs(shift.semitones) < 0.004)) && !shift?.pending;
      },
    });
    this.stage.addEventListener("contextmenu", (event) => { if (this.song && !event.defaultPrevented) this.labels.openFor(event); });

    toggle.addEventListener("click", () => this.show(!this.open));
    document.addEventListener("pointerdown", (event) => { if (!event.target.closest?.(".practice-menu")) this.closeMenus(); });
    document.addEventListener("keydown", (event) => this.onKey(event));
    backend0.addEventListener("tracks", () => this.refreshTakes());
    document.addEventListener("keydown", (event) => {
      if (event.key === "Escape" && this.open && !event.defaultPrevented && !/^(INPUT|SELECT|TEXTAREA)$/.test(event.target?.tagName ?? "")) {
        if (this.noteEditor.open) return;
        if ((this.menus ?? []).some((m) => !m.pop.hidden)) { this.closeMenus(); return; }
        if (!this.labels.pop.hidden) this.labels.closePop();
        else if (this.review.open) this.review.show(false);
        else this.show(false);
      }
    });
    const backend = window.__JUCE__.backend;
    backend.addEventListener("practice", (event) => this.onPractice(event));
    backend.addEventListener("practicePitch", (event) => this.onPitch(event));
    backend.addEventListener("practiceScore", (event) => this.onScore(event));
    backend.addEventListener("practiceReport", (report) => this.showReport(report));

    practice("state").then((state) => this.applyState(state)).catch(() => {});
    Juce.getNativeFunction("uiPref")("practiceShown").then((shown) => { if (shown === "1") this.show(true, false); }).catch(() => {});

    new ResizeObserver(() => this.draw()).observe(this.stage);
    const frame = () => {
      if (this.open && !document.hidden) this.draw();
      requestAnimationFrame(frame);
    };
    requestAnimationFrame(frame);
  }

  //==============================================================================
  build() {
    const s = this.section;
    s.replaceChildren();

    // Top bar: the song, the guide level and the pass score.
    const bar = html("div", "practice-bar");
    const title = html("div", "practice-title");
    this.songLabel = html("strong", "practice-song", "No song yet");
    this.songInfo = html("small", "practice-info", "Open a song and sing its melody");
    title.append(this.songLabel, this.songInfo);

    this.openButton = Object.assign(html("button", "tool is-accent practice-open", "Open song…"),
                                    { type: "button", title: "Choose a song: its voice becomes the melody to sing and the guide, the rest the backing" });
    this.openButton.addEventListener("click", () => practice("open", { split: true }));
    this.voiceButton = Object.assign(html("button", "text-button practice-voice", "Voice only…"),
                                     { type: "button", title: "Choose a recording of a voice on its own (an a cappella or guide vocal): no splitting" });
    this.voiceButton.addEventListener("click", () => practice("open", { split: false }));

    this.libraryButton = Object.assign(html("button", "text-button practice-library-button", "Library"),
                                       { type: "button", title: "Songs you've prepared before: open one without splitting it again" });
    this.libraryButton.addEventListener("click", () => this.toggleLibrary());

    this.lyricsButton = Object.assign(html("button", "text-button practice-library-button", "Lyrics"),
                                      { type: "button", title: "Add the song's lyrics (paste them or import an .lrc file): they're timed to the voice and light up as you sing" });
    this.lyricsButton.addEventListener("click", () => this.toggleLyricsEditor());

    const guide = html("label", "practice-guide");
    guide.title = "How loud the original singer plays under you (all the way down mutes it)";
    this.guideSlider = Object.assign(document.createElement("input"), { type: "range", min: 0, max: 150, step: 1, value: 35 });
    this.guideValue = html("span", "practice-guide-value", "35%");
    this.guideSlider.addEventListener("input", () => {
      const level = Number(this.guideSlider.value) / 100;
      this.guideValue.textContent = level <= 0 ? "Off" : `${Math.round(level * 100)}%`;
      practice("guide", { level });
    });
    guide.append(html("span", "", "Guide"), this.guideSlider, this.guideValue);

    // The music under you (the song without its voice).
    const backing = html("label", "practice-guide practice-backing");
    backing.title = "How loud the backing music plays (the song without its voice)";
    this.backingSlider = Object.assign(document.createElement("input"), { type: "range", min: 0, max: 150, step: 1, value: 100 });
    this.backingValue = html("span", "practice-guide-value", "100%");
    this.backingSlider.addEventListener("input", () => {
      const level = Number(this.backingSlider.value) / 100;
      this.backingValue.textContent = level <= 0 ? "Off" : `${Math.round(level * 100)}%`;
      practice("backing", { level });
    });
    this.backingSlider.addEventListener("dblclick", () => { this.backingSlider.value = "100"; this.backingSlider.dispatchEvent(new Event("input")); });
    backing.append(html("span", "", "Music"), this.backingSlider, this.backingValue);

    // Moves the notes against the sound, for a setup whose latency isn't reported right.
    const sync = html("label", "practice-guide practice-sync");
    sync.title = "If the notes reach the line before or after you hear them, nudge them here (ms; positive = later)";
    this.syncSlider = Object.assign(document.createElement("input"), { type: "range", min: -200, max: 200, step: 5, value: 0 });
    this.syncValue = html("span", "practice-guide-value", "0 ms");
    this.syncSlider.addEventListener("input", () => {
      this.syncValue.textContent = `${this.syncSlider.value} ms`;
      practice("sync", { ms: Number(this.syncSlider.value) });
    });
    this.syncSlider.addEventListener("dblclick", () => { this.syncSlider.value = "0"; this.syncSlider.dispatchEvent(new Event("input")); });
    sync.append(html("span", "", "Picture sync"), this.syncSlider, this.syncValue);

    // The speed of the whole song (the pitch stays); phrase and section loops use it too.
    this.loopSpeed = 1;
    const speedLabel = html("label", "practice-speed");
    speedLabel.title = "Play the song slower or faster without changing its pitch";
    this.speedSelect = select(SPEEDS.map((s) => [s, `${Math.round(s * 100)}%`]), 1);
    this.speedSelect.addEventListener("change", () => this.onSpeedChange());
    speedLabel.append(html("span", "", "Speed"), this.speedSelect);

    // The key of the whole song (and of its loops): semitones plus cents, independent of the speed.
    const keyLabel = html("label", "practice-speed");
    keyLabel.title = "Change the key of the song without changing its speed (the notes to sing move with it)";
    this.keySelect = select(Array.from({ length: 25 }, (_, i) => i - 12).map((k) => [k, k === 0 ? "Original" : `${k > 0 ? "+" : "−"}${Math.abs(k)} st`]), 0);
    this.centsSelect = select(Array.from({ length: 11 }, (_, i) => (i - 5) * 10).map((c) => [c, c === 0 ? "0 ¢" : `${c > 0 ? "+" : "−"}${Math.abs(c)} ¢`]), 0);
    this.keySelect.addEventListener("change", () => this.onSpeedChange());
    this.centsSelect.addEventListener("change", () => this.onSpeedChange());
    // The better-sounding copy of a key change: offered for every change (see askQuality), and here afterwards.
    this.qualityMode = "ask"; // or "always": made without asking
    Juce.getNativeFunction("uiPref")("practiceQuality").then((v) => { if (v === "always") { this.qualityMode = "always"; if (this.qualityAlways) this.qualityAlways.checked = true; } }).catch(() => {});
    this.qualityButton = Object.assign(html("button", "text-button practice-quality", "Better sound"), { type: "button" });
    this.qualityButton.hidden = true;
    this.qualityButton.addEventListener("click", () => {
      if (this.qualityState === "live") practice("quality");
      else if (this.qualityState === "best") this.askQuality(true);
    });
    keyLabel.append(html("span", "", "Key"), this.keySelect, this.centsSelect, this.qualityButton);

    const restart = Object.assign(html("button", "tool practice-restart practice-strip-button", "⏮"), { type: "button", title: "From the top: back to the start and play (Home)" });
    restart.setAttribute("aria-label", "From the top");
    restart.addEventListener("click", () => this.startFromTop());

    // A count-in before the song starts, so you can take a breath and think of the first note.
    this.countIn = 0;
    const countLabel = html("label", "practice-speed");
    countLabel.title = "Count down before the song starts from the top, with the first note to sing";
    this.countSelect = select([[0, "Off"], [3, "3 · 2 · 1"], [5, "5 s"]], 0);
    this.countSelect.addEventListener("change", () => {
      this.countIn = Number(this.countSelect.value);
      Juce.getNativeFunction("uiPref")("practiceCountIn", String(this.countIn));
    });
    Juce.getNativeFunction("uiPref")("practiceCountIn").then((v) => {
      const n = Number(v);
      if ([3, 5].includes(n)) { this.countIn = n; this.countSelect.value = String(n); }
    }).catch(() => {});
    countLabel.append(html("span", "", "Count-in"), this.countSelect);

    this.notesButton = Object.assign(html("button", "text-button practice-library-button", "Edit notes"),
                                     { type: "button", title: "Fix the notes you're meant to sing: take out backing singers, move or split notes, fix an octave" });
    this.notesButton.addEventListener("click", () => this.noteEditor.show(true));

    this.labelsButton = Object.assign(html("button", "text-button practice-library-button", "Labels"),
                                      { type: "button", title: "Cues for the singer (Grit, Prepare position, Slower, Piano, Forte...) you can put on notes: right-click a note. This opens the label library" });
    this.labelsButton.addEventListener("click", () => this.labels.toggleEditor());

    this.reportButton = Object.assign(html("button", "tool practice-report-button", "Report"),
                                      { type: "button", title: "How this pass went, and the phrases worth looping" });
    this.reportButton.addEventListener("click", () => practice("report").then((report) => this.showReport(report, true)));

    this.reviewButton = Object.assign(html("button", "tool practice-review-button", "Review take"),
                                      { type: "button", title: "See what you sang over the song's notes, to find where to work on your tuning" });
    this.reviewButton.addEventListener("click", () => this.review.show(true));

    this.passLabel = html("div", "practice-pass");
    this.passLabel.append(html("span", "practice-pass-value", "–"), html("small", "", "this pass"));

    this.exitButton = Object.assign(html("button", "tool practice-exit", "✕"),
                                    { type: "button", title: "Leave Practice and go back to the Live view (Esc)" });
    this.exitButton.setAttribute("aria-label", "Exit practice");
    this.exitButton.addEventListener("click", () => this.show(false));

    // The song's own things (open, lyrics, notes, labels) in one menu; the set-up controls in another.
    this.menus = [];
    const menu = (label, title, items, className = "") => {
      const wrap = html("span", `practice-menu ${className}`);
      const button = Object.assign(html("button", "tool practice-menu-button", label), { type: "button", title });
      button.setAttribute("aria-haspopup", "true");
      button.setAttribute("aria-expanded", "false");
      const pop = html("div", "practice-pop");
      pop.hidden = true;
      pop.append(...items);
      button.addEventListener("click", () => {
        const on = pop.hidden;
        this.closeMenus();
        pop.hidden = !on;
        button.setAttribute("aria-expanded", String(on));
      });
      wrap.append(button, pop);
      this.menus.push({ button, pop });
      return { wrap, button, pop };
    };
    const openInDaw = Object.assign(html("button", "text-button practice-library-button", "Open in DAW"),
                                    { type: "button", title: "Take this song (backing, guide, your takes and the notes to sing) to the DAW" });
    openInDaw.addEventListener("click", () => document.querySelector(".studio .open-in-daw")?.click());
    const songMenu = menu("Song ▾", "Open a song, its lyrics, notes and labels",
                          [this.openButton, this.voiceButton, this.libraryButton, this.lyricsButton, this.notesButton, this.labelsButton, openInDaw], "practice-song-menu");
    // (choosing something closes the menu)
    songMenu.pop.addEventListener("click", (event) => { if (event.target.closest("button")) this.closeMenus(); });
    this.songMenuButton = songMenu.button;

    // Settings: what is set once and left.
    const alwaysLabel = html("label", "practice-quality-always");
    alwaysLabel.title = "A key change plays at once with a quick live change; the better-sounding copy keeps the voice's character and takes a little while";
    this.qualityAlways = Object.assign(document.createElement("input"), { type: "checkbox" });
    this.qualityAlways.addEventListener("change", () => this.setQualityMode(this.qualityAlways.checked ? "always" : "ask"));
    alwaysLabel.append(this.qualityAlways, html("span", "", "Always make the better-sounding key change"));
    const tracksLabel = html("label", "practice-quality-always");
    tracksLabel.title = "Show the Live track list and recorder under Practice (levels and mutes of every row)";
    const showTracks = Object.assign(document.createElement("input"), { type: "checkbox" });
    showTracks.addEventListener("change", () => document.body.classList.toggle("practice-shows-tracks", showTracks.checked));
    tracksLabel.append(showTracks, html("span", "", "Show the Live tracks below"));
    const settingsMenu = menu("⚙", "Settings: count-in, picture sync, key change quality, the Live tracks", [countLabel, sync, alwaysLabel, tracksLabel], "practice-settings-menu");

    settingsMenu.button.setAttribute("aria-label", "Settings");
    const mix = html("div", "practice-mix");
    mix.append(keyLabel, speedLabel, guide, backing);
    const right = html("div", "practice-bar-right");
    right.append(this.passLabel, this.reportButton, settingsMenu.wrap, this.exitButton);
    bar.append(title, songMenu.wrap, mix, right);

    // The transport: play, phrases, record, where you are, and the takes.
    this.transportState = { position: 0, length: 0, playing: false };
    this.recordingSeconds = -1;
    const stripButton = (text, title, label, onClick, className = "") => {
      const button = Object.assign(html("button", `tool practice-strip-button ${className}`, text), { type: "button", title });
      button.setAttribute("aria-label", label);
      button.addEventListener("click", onClick);
      return button;
    };
    this.strip = html("div", "practice-strip");
    const previous = stripButton("◀", "Previous phrase, or back to the start of this one (←)", "Previous phrase", () => this.stepPhrase(-1));
    this.playButton = stripButton("▶", "Play or pause (Space)", "Play", () => transport(this.transportState.playing ? "pause" : "play"), "practice-play");
    const next = stripButton("▶▏", "Next phrase (→)", "Next phrase", () => this.stepPhrase(1));
    this.loopButton = stripButton("Loop phrase", "Loop the phrase at the playhead, or go back to the whole song (P)", "Loop phrase", () => this.toggleLoop(), "practice-strip-text");
    this.recordButton = stripButton("", "Record a take over the song (R). It ends by itself when the song stops or you jump", "Record", () => this.toggleRecord(), "practice-record");
    this.recordButton.append(html("span", "practice-record-dot"), html("span", "practice-record-label", "Record"));
    this.timeLabel = html("span", "practice-time", "0:00.0 / 0:00.0");
    this.scrub = html("div", "practice-scrub");
    this.scrub.title = "Click to go there";
    this.scrubFill = html("div", "practice-scrub-fill");
    this.scrub.append(this.scrubFill);
    this.scrub.addEventListener("pointerdown", (event) => {
      if (!this.song || !(this.transportState.length > 0)) return;
      const box = this.scrub.getBoundingClientRect();
      transport("seek", clamp((event.clientX - box.left) / box.width) * this.transportState.length);
    });
    this.takesButton = stripButton("Takes", "Your recordings over this song: listen, review, mute or remove them (T)", "Takes", () => this.toggleTakes(), "practice-strip-text");
    this.strip.append(restart, previous, this.playButton, next, this.loopButton, this.recordButton, this.timeLabel, this.scrub, this.takesButton);

    // The takes: a drawer, closed until asked for, so the lane keeps its height.
    this.takes = [];
    this.takesDrawer = html("div", "practice-takes");
    this.takesDrawer.hidden = true;

    // Songs prepared before.
    this.library = html("div", "practice-library");
    this.library.hidden = true;

    // Looping one phrase: what's looping, how slow, which key, and the way back.
    this.loopKey = 0;
    this.weak = [];
    this.loopBar = html("div", "practice-loop");
    this.loopBar.hidden = true;
    this.loopLabel = html("span", "practice-loop-label");
    const relooped = () => {
      const loop = this.song?.loop;
      if (loop?.section >= 0) this.loopSection(loop.section);
      else if (loop) this.loopPhrase(loop.phrase);
    };
    this.relooped = relooped;
    this.nextWeak = Object.assign(html("button", "tool", "Next weak phrase"), { type: "button" });
    this.nextWeak.addEventListener("click", () => {
      const at = this.weak.indexOf(this.song?.loop?.phrase);
      this.loopPhrase(this.weak[(at + 1) % this.weak.length]);
    });
    const back = Object.assign(html("button", "tool is-accent", "Back to the song"), { type: "button" });
    back.addEventListener("click", () => practice("unloop"));
    this.loopBar.append(this.loopLabel, this.nextWeak, back);

    // Preparing a song.
    this.progress = html("div", "practice-progress");
    this.progress.hidden = true;
    this.progressText = html("span", "practice-progress-text");
    this.progressBar = html("div", "practice-progress-bar");
    this.progressBar.append(html("div"));
    this.progressCancel = Object.assign(html("button", "text-button", "Cancel"), { type: "button" });
    this.progressCancel.addEventListener("click", () => practice("cancel"));
    this.progress.append(this.progressText, this.progressBar, this.progressCancel);

    // The lane: target notes scrolling past, your pitch on top.
    this.stage = html("div", "practice-stage");
    this.canvas = document.createElement("canvas");
    this.tuner = html("div", "practice-tuner");
    this.empty = html("div", "practice-empty");
    this.empty.append(html("p", "big", "Practise any song"),
                      html("p", "", "Open a song: MicFX takes the voice out, keeps it as a quiet guide and turns its melody into notes to sing. Sing in any octave; each note turns green when you're within a quarter of a semitone."));
    const emptyOpen = Object.assign(html("button", "tool is-accent", "Open song…"), { type: "button" });
    emptyOpen.addEventListener("click", () => practice("open", { split: true }));
    this.empty.append(emptyOpen);
    // The chord the backing plays now (heard from it, as the live harmonies follow it).
    this.chordChip = html("div", "practice-chord");
    this.chordChip.title = "The chord the song plays now";
    this.chordChip.hidden = true;
    // "Get ready": the count-in before the song starts.
    this.ready = html("div", "practice-ready");
    this.ready.hidden = true;
    this.readyNumber = html("div", "practice-ready-number");
    this.readyText = html("div", "practice-ready-text");
    this.ready.append(this.readyNumber, this.readyText, Object.assign(html("small", "", "Click to start now"), {}));
    this.ready.addEventListener("pointerdown", (event) => { event.stopPropagation(); this.countToken++; this.ready.hidden = true; transport("play"); });
    this.countToken = 0;
    this.stage.append(this.canvas, this.tuner, this.chordChip, this.empty, this.ready);
    this.stage.addEventListener("pointerdown", (event) => this.onStageClick(event));

    // The song's sections (song map): click one to loop it.
    this.sections = null; // [{ name, kind, letter, colour, start, end }], "finding", or null (not looked for)
    this.sectionStrip = html("div", "practice-sections");

    // The phrases, scored as you go; click one to go back to it.
    this.phraseStrip = html("div", "practice-phrases");

    this.message = html("div", "practice-message");
    // The pass report, over the lane.
    this.report = html("div", "practice-report");
    this.report.hidden = true;
    this.stage.append(this.report);
    this.report.addEventListener("pointerdown", (event) => event.stopPropagation());

    // Lyrics: the line being sung (its words light up) and the next one; and their editor.
    this.lyrics = [];          // [{ text, start, end, pinned, words: [{ text, start }] }] in the song's time as it plays
    this.karaoke = html("div", "practice-karaoke");
    this.karaoke.hidden = true;
    this.karaokeNow = html("div", "practice-karaoke-now");
    this.karaokeNext = html("div", "practice-karaoke-next");
    this.karaokeCues = html("div", "practice-karaoke-cues");
    this.karaoke.append(this.karaokeCues, this.karaokeNow, this.karaokeNext);
    this.karaokeLine = -2; this.karaokeCueLine = -2;
    this.buildLyricsEditor();

    // A modal card while a song is being prepared: nothing else in the view can be used meanwhile.
    this.overlay = html("div", "practice-overlay");
    this.overlay.hidden = true;
    this.overlay.setAttribute("role", "alertdialog");
    this.overlay.setAttribute("aria-modal", "true");
    this.overlay.setAttribute("aria-live", "polite");
    const card = html("div", "practice-overlay-card");
    this.overlayName = html("strong", "practice-overlay-name");
    this.overlaySteps = html("ol", "practice-overlay-steps");
    for (const key of ["reading", "loading", "splitting", "listening"]) {
      const item = html("li", "", PHASE_SHORT[key]);
      item.dataset.phase = key;
      this.overlaySteps.append(item);
    }
    this.overlayBar = html("div", "practice-progress-bar");
    this.overlayBar.append(html("div"));
    this.overlayInfo = html("small", "practice-overlay-info");
    this.overlayCancel = Object.assign(html("button", "tool", "Cancel"), { type: "button" });
    this.overlayCancel.addEventListener("click", () => practice("cancel"));
    card.append(this.overlayName, this.overlaySteps, this.overlayBar, this.overlayInfo, this.overlayCancel);
    this.overlay.append(card);
    // (keys can't reach the controls behind it)
    this.overlay.addEventListener("keydown", (event) => { if (event.key === "Escape") practice("cancel"); event.stopPropagation(); });

    s.append(bar, this.library, this.lyricsEditor, this.loopBar, this.progress, this.stage, this.karaoke, this.strip, this.takesDrawer, this.sectionStrip, this.phraseStrip, this.message, this.overlay);
  }

  async onSpeedChange() {
    this.loopSpeed = Number(this.speedSelect.value);
    this.loopKey = Number(this.keySelect.value) + Number(this.centsSelect.value) / 100;
    const key = this.loopKey;
    // The whole song changes (heard as soon as the part at the playhead is ready); a loop
    // playing now is rendered again to match.
    const changed = practice("speed", { speed: this.loopSpeed, semitones: key });
    if (this.song?.loop) this.relooped();
    // Any change of key: the live change moves the voice's character (more the further it goes), so offer
    // the better copy every time, or make it straight away when that was asked for.
    if (Math.abs(key) < KEY_CHANGED) return;
    if (this.qualityMode === "always") {
      try { await changed; } catch { return; }
      if (this.loopKey === key) practice("quality");
    } else this.askQuality();
  }

  closeMenus() {
    for (const { button, pop } of this.menus ?? []) {
      pop.hidden = true;
      button.setAttribute("aria-expanded", "false");
    }
  }

  setQualityMode(mode) {
    if (this.qualityAlways) this.qualityAlways.checked = mode === "always";
    if (mode === this.qualityMode) return;
    this.qualityMode = mode;
    Juce.getNativeFunction("uiPref")("practiceQuality", mode);
  }

  //==============================================================================
  // The transport strip.

  // From the "meters" event: the transport and how long the recorder has run (-1: not recording).
  onTransport(state, recording) {
    if (!state) return;
    this.transportState = state;
    if (!this.open) { this.recordingSeconds = recording ?? -1; return; }
    const playing = Boolean(state.playing);
    if (this.playButton.dataset.playing !== String(playing)) {
      this.playButton.dataset.playing = String(playing);
      this.playButton.textContent = playing ? "⏸" : "▶";
      this.playButton.setAttribute("aria-label", playing ? "Pause" : "Play");
    }
    const length = this.songLength();
    this.timeLabel.textContent = `${formatDuration(state.position ?? 0)} / ${formatDuration(length)}`;
    this.scrubFill.style.width = `${clamp(length > 0 ? (state.position ?? 0) / length : 0) * 100}%`;

    const was = this.recordingSeconds >= 0, now = (recording ?? -1) >= 0;
    this.recordingSeconds = recording ?? -1;
    if (was !== now || this.recordButton.dataset.on === undefined) {
      this.recordButton.dataset.on = String(now);
      this.recordButton.classList.toggle("is-recording", now);
      this.recordButton.setAttribute("aria-pressed", String(now));
      if (was && !now && this.song) {
        this.setMessage("Take saved. Open Takes to listen to it or review it.");
        setTimeout(() => this.refreshTakes(), 400);
      }
    }
    this.recordButton.querySelector(".practice-record-label").textContent = now ? `Stop ${formatDuration(this.recordingSeconds)}` : "Record";
  }

  // The song's length as it plays now (takes can run past it; the song's own rows decide).
  songLength() {
    return this.songSeconds > 0 ? this.songSeconds : this.song?.seconds > 0 ? this.song.seconds : this.transportState.length ?? 0;
  }

  async toggleRecord() {
    if (!this.recorder) return;
    await this.recorder.toggle();
    const status = this.recorder.status;
    if (status?.classList.contains("is-error")) this.setMessage(status.textContent, true);
  }

  // The phrase at (or just before) the playhead.
  phraseNow() {
    const phrases = this.song?.phrases ?? [];
    const t = this.now();
    let at = -1;
    phrases.forEach((p, i) => { if (p.start - 1.6 <= t) at = i; });
    return at;
  }

  stepPhrase(by) {
    const phrases = this.song?.phrases ?? [];
    if (!phrases.length) return;
    const at = this.phraseNow();
    let to = at + by;
    // (back: first to the start of the phrase being sung, then to the one before)
    if (by < 0 && at >= 0 && this.now() > phrases[at].start + 1.0) to = at;
    to = Math.max(0, Math.min(phrases.length - 1, to));
    this.goTo(Math.max(0, phrases[to].start - 1.5));
  }

  toggleLoop() {
    if (!this.song) return;
    if (this.song.loop) practice("unloop");
    else this.loopPhrase(Math.max(0, this.phraseNow()));
  }

  stepSpeed(by) {
    if (!this.song) return;
    const at = SPEEDS.indexOf(nearestSpeed(this.loopSpeed));
    const to = Math.max(0, Math.min(SPEEDS.length - 1, at + by));
    if (to === at) return;
    this.speedSelect.value = String(SPEEDS[to]);
    this.onSpeedChange();
  }

  toggleGuide() {
    const level = Number(this.guideSlider.value);
    if (level > 0) this.guideBefore = level;
    this.guideSlider.value = String(level > 0 ? 0 : this.guideBefore ?? 35);
    this.guideSlider.dispatchEvent(new Event("input"));
  }

  onKey(event) {
    if (!this.open || event.defaultPrevented || event.metaKey || event.ctrlKey || event.altKey || typing(event)) return;
    if (this.noteEditor.open || this.review.open || !this.overlay.hidden || this.qualityDialog || !this.lyricsEditor.hidden) return;
    const actions = {
      ArrowLeft: () => this.stepPhrase(-1), ArrowRight: () => this.stepPhrase(1), Home: () => this.startFromTop(),
      p: () => this.toggleLoop(), g: () => this.toggleGuide(), t: () => this.toggleTakes(),
      "-": () => this.stepSpeed(-1), "+": () => this.stepSpeed(1), "=": () => this.stepSpeed(1),
    };
    const action = actions[event.key.length === 1 ? event.key.toLowerCase() : event.key];
    if (!action || !this.song) return;
    event.preventDefault();
    event.target.blur?.();
    action();
  }

  //==============================================================================
  // The takes drawer.
  toggleTakes(on = this.takesDrawer.hidden) {
    this.takesDrawer.hidden = !on;
    this.takesButton.classList.toggle("is-on", on);
    if (on) this.refreshTakes();
  }

  async refreshTakes() {
    if (!this.open) return;
    let takes = [];
    try { takes = (await practice("takes")) ?? []; } catch { /* no engine */ }
    this.takes = takes;
    this.takesButton.textContent = takes.length ? `Takes (${takes.length})` : "Takes";
    if (this.takesDrawer.hidden) return;
    const drawer = this.takesDrawer;
    drawer.replaceChildren();
    if (!takes.length) {
      drawer.append(html("p", "practice-library-empty", "No takes yet. Press Record (R) and sing: a take ends by itself when the song stops, and lands here."));
      return;
    }
    takes.forEach((take, i) => {
      const row = html("div", `practice-take${take.muted ? " is-muted" : ""}`);
      const text = html("div", "practice-library-text");
      const shift = describeShift(take);
      text.append(html("strong", "", `Take ${i + 1}`),
                  html("small", "", [`from ${formatDuration(take.start)}`, formatDuration(take.seconds), ...shift, take.muted ? "muted" : ""].filter(Boolean).join(" · ")));
      const button = (label, title, onClick, className = "tool") => {
        const b = Object.assign(html("button", className, label), { type: "button", title });
        b.addEventListener("click", onClick);
        return b;
      };
      const listen = button("Listen", "Play the song from where this take starts, with the take heard", async () => {
        if (take.muted) await setTrack(take.id, { muted: false });
        this.goTo(Math.max(0, take.start));
      }, "tool is-accent");
      const review = button("Review", "Your pitch over the song's notes, with where to focus", () => this.review.show(true, take.id));
      const mute = button(take.muted ? "Unmute" : "Mute", "Whether this take is heard when the song plays",
                          async () => { await setTrack(take.id, { muted: !take.muted }); this.refreshTakes(); }, "text-button");
      const remove = button("Remove", "Take it off this song (the recorded file stays in your recordings folder)",
                            async () => { await removeTrack(take.id); this.refreshTakes(); }, "text-button");
      row.append(text, listen, review, mute, remove);
      drawer.append(row);
    });
  }

  // `settings`: opened from the "Best sound" chip, to change the "always" choice.
  askQuality(settings = false) {
    this.qualityDialog?.remove();
    const dialog = this.qualityDialog = html("div", "practice-overlay practice-quality-dialog");
    dialog.setAttribute("role", "alertdialog");
    dialog.setAttribute("aria-modal", "true");
    const card = html("div", "practice-overlay-card");
    const render = Object.assign(html("button", "tool is-accent", settings ? "Done" : "Make it sound better"), { type: "button" });
    const keep = Object.assign(html("button", "tool", "Keep the live version"), { type: "button" });
    keep.hidden = settings;
    const always = Object.assign(document.createElement("input"), { type: "checkbox", checked: this.qualityMode === "always" });
    const alwaysLabel = html("label", "practice-quality-always");
    alwaysLabel.append(always, html("span", "", "Always make the better version, without asking"));
    const buttons = html("div", "practice-overlay-buttons");
    buttons.append(keep, render);
    const big = Math.abs(this.loopKey) >= BIG_JUMP;
    card.append(html("strong", "practice-overlay-name", settings ? "Key change quality" : big ? "Big key change" : "Key change"),
                html("small", "practice-overlay-info", settings
                  ? "The song plays in its new key at once (the live version), and a better-sounding copy that keeps the voice's character is prepared behind it."
                  : `It plays now${big ? ", but the voice can sound thin or squeaky this far from the original" : ", with a quick live change that colours the voice a little"}. The better version keeps the voice's character; it takes a little while to prepare, and the live one keeps playing meanwhile.`),
                alwaysLabel, buttons);
    dialog.append(card);
    const close = () => {
      dialog.remove();
      if (this.qualityDialog === dialog) this.qualityDialog = null;
      this.setQualityMode(always.checked ? "always" : "ask");
    };
    keep.addEventListener("click", () => { always.checked = false; close(); });
    render.addEventListener("click", () => { close(); if (!settings) practice("quality"); });
    dialog.addEventListener("keydown", (event) => { if (event.key === "Escape") { always.checked = this.qualityMode === "always"; close(); } event.stopPropagation(); });
    this.section.append(dialog);
    render.focus();
  }

  // The chip by the key: "Better sound" while the live change plays, then how the better copy is coming on.
  updateQuality() {
    const shift = this.song?.shift;
    const keyed = Boolean(shift) && !this.song?.loop && Math.abs((shift.pending && shift.target ? shift.target : shift).semitones) >= KEY_CHANGED;
    this.qualityState = !keyed ? "none" : shift.live ? "live" : shift.pending || shift.progress < 1 ? "preparing" : "best";
    const button = this.qualityButton;
    button.hidden = !keyed;
    button.disabled = this.qualityState === "preparing";
    button.classList.toggle("is-best", this.qualityState === "best");
    button.textContent = { live: "Better sound", preparing: "Preparing…", best: "✓ Best sound" }[this.qualityState] ?? "";
    button.title = { live: "The key change plays live, which colours the voice a little. Click to prepare the better-sounding copy",
                     preparing: "The better-sounding copy is being prepared; the song keeps playing meanwhile",
                     best: "This key plays from the better-sounding copy. Click to choose whether it's always made" }[this.qualityState] ?? "";
  }

  async toggleLibrary(on = this.library.hidden) {
    this.library.hidden = !on;
    this.libraryButton.classList.toggle("is-on", on);
    if (!on) return;
    this.lyricsEditor.hidden = true;
    this.lyricsButton.classList.remove("is-on");
    let songs = [];
    try { songs = await practice("library"); } catch { /* no backend */ }
    this.library.replaceChildren();
    if (!songs?.length) {
      this.library.append(html("p", "practice-library-empty", "No songs yet. Every song you open is saved here with its voice and backing, so it never needs splitting twice."));
      return;
    }
    for (const song of songs) {
      const row = html("div", `practice-library-row${song.current ? " is-current" : ""}`);
      const name = html("strong", "", song.name);
      const info = html("small", "", [formatDuration(song.seconds), song.key, song.voiceOnly ? "voice only" : "",
                                                    song.passes ? `best ${Math.round(song.best)} · last ${Math.round(song.last)} · ${song.passes} pass${song.passes === 1 ? "" : "es"}` : "",
                                                    song.current ? "open now" : ""].filter(Boolean).join(" · "));
      const text = html("div", "practice-library-text");
      text.append(name, info);
      const open = Object.assign(html("button", "tool is-accent", "Open"), { type: "button" });
      open.addEventListener("click", async () => {
        const result = await practice("openCached", { id: song.id });
        if (result?.ok) this.toggleLibrary(false);
        else if (result?.error) this.setMessage(result.error, true);
      });
      const forget = Object.assign(html("button", "text-button", "Remove"), { type: "button", title: "Delete this song's saved stems (you can open the original again later)", disabled: song.current });
      forget.addEventListener("click", async () => { await practice("forget", { id: song.id }); this.toggleLibrary(true); });
      row.append(text, open, forget);
      this.library.append(row);
    }
  }

  show(on, remember = true) {
    this.open = on;
    this.section.hidden = !on;
    this.workspace.hidden = on;
    this.toggle.setAttribute("aria-pressed", String(on));
    document.body.classList.toggle("is-practice", on);
    practice("view", { open: on }).then((state) => this.applyState(state)).catch(() => {});
    if (remember) Juce.getNativeFunction("uiPref")("practiceShown", on ? "1" : "0");
    if (on) { this.draw(); this.refreshTakes(); }
    else if (this.review.open) this.review.show(false);
    if (!on) this.closeMenus();
  }

  //==============================================================================
  // Lyrics.
  buildLyricsEditor() {
    const editor = html("div", "practice-lyrics-editor");
    editor.hidden = true;
    this.lyricsEditor = editor;

    const left = html("div", "practice-lyrics-paste");
    this.lyricsText = Object.assign(document.createElement("textarea"), {
      placeholder: "Paste the lyrics here, one sung line per line (or the text of an .lrc file with its times).",
      spellcheck: false,
    });
    const place = Object.assign(html("button", "tool is-accent", "Place on the voice"), { type: "button",
      title: "Times every line by matching its syllables to the notes found in the voice (lines you nudged stay put)" });
    place.addEventListener("click", async () => {
      const text = this.lyricsText.value;
      const same = text.trim() === this.lyrics.map((l) => l.text).join("\n").trim();
      const lines = same ? await practice("alignLyrics", { all: false }) : await practice("lyrics", { text });
      this.setLyrics(lines);
      this.setMessage(lines?.length ? "Lyrics placed on the voice. Nudge any line that's off; it stays put from then on." : "");
    });
    const importButton = Object.assign(html("button", "tool", "Import .lrc or text…"), { type: "button" });
    importButton.addEventListener("click", () => practice("importLyrics"));
    const exportButton = Object.assign(html("button", "text-button", "Export .lrc"), { type: "button", title: "Save the lyrics with their times as an .lrc file" });
    exportButton.addEventListener("click", () => practice("exportLyrics"));
    const clear = Object.assign(html("button", "text-button", "Clear"), { type: "button" });
    clear.addEventListener("click", async () => { this.lyricsText.value = ""; this.setLyrics(await practice("lyrics", { text: "" })); });
    const buttons = html("div", "practice-lyrics-buttons");
    buttons.append(place, importButton, exportButton, clear);
    left.append(this.lyricsText, buttons,
                html("p", "practice-lyrics-note", "Plain lines are placed by matching their syllables to the notes found in the voice; .lrc times are kept as they are."));

    this.lyricsList = html("div", "practice-lyrics-list");
    editor.append(left, this.lyricsList);
  }

  toggleLyricsEditor(on = this.lyricsEditor.hidden) {
    this.lyricsEditor.hidden = !on;
    this.lyricsButton.classList.toggle("is-on", on);
    if (on) {
      this.toggleLibrary(false);
      if (!this.lyricsText.value.trim()) this.lyricsText.value = this.lyrics.map((l) => l.text).join("\n");
      this.buildLyricsList();
    }
  }

  setLyrics(lines) {
    this.lyrics = (Array.isArray(lines) ? lines : []).map((line) => {
      const words = [];
      for (let i = 0; i + 1 < (line.words ?? []).length; i += 2) words.push({ text: line.words[i], start: Number(line.words[i + 1]) });
      return { ...line, start: Number(line.start), end: Number(line.end), words };
    });
    this.karaokeLine = -2; this.karaokeCueLine = -2;
    this.lyricsButton.classList.toggle("has-lyrics", this.lyrics.length > 0);
    if (!this.lyricsEditor.hidden) this.buildLyricsList();
  }

  buildLyricsList() {
    const list = this.lyricsList;
    list.replaceChildren();
    this.karaokeLine = -2; this.karaokeCueLine = -2; // (marks the line sung now again)
    if (!this.lyrics.length) {
      list.append(html("p", "practice-lyrics-note", this.song ? "No lyrics yet." : "Open a song first."));
      return;
    }
    this.lyrics.forEach((line, i) => {
      const row = html("div", `practice-lyrics-row${line.pinned ? " is-pinned" : ""}`);
      const time = Object.assign(html("button", "practice-lyrics-time", line.timed ? formatDuration(Math.max(0, line.start)) : "–"),
                                 { type: "button", title: "Play from this line" });
      time.addEventListener("click", () => this.goTo(Math.max(0, line.start - 1)));
      const nudge = (label, by, title) => {
        const b = Object.assign(html("button", "tool practice-lyrics-nudge", label), { type: "button", title });
        b.addEventListener("click", async () => this.setLyrics(await practice("nudgeLyric", by === "here" ? { line: i, at: this.now() } : { line: i, by })));
        return b;
      };
      row.append(time, html("span", "practice-lyrics-text", line.text),
                 nudge("−0.1", -0.1, "A tenth of a second earlier"), nudge("+0.1", 0.1, "A tenth of a second later"),
                 nudge("Here", "here", "Start this line at the playhead"));
      if (line.pinned) row.title = "Set by hand (or by the .lrc file): kept when the lines are placed again";
      list.append(row);
    });
  }

  // The karaoke lines for `now` (called every frame: rebuilt only when the line changes).
  drawLyrics(now) {
    const lines = this.lyrics;
    this.karaoke.hidden = !this.song || !lines.length;
    if (this.karaoke.hidden) return;
    // The line being sung, or the next one (shown a moment early).
    let index = lines.findIndex((l) => now < l.end + 0.3);
    if (index > 0 && now < lines[index].start - 0.6 && now < lines[index - 1].end + 1.5) index -= 1;
    // The coach's cues for this line (the labels on its notes and phrases), above the words.
    const marks = this.labels?.annotations;
    if (marks !== this.karaokeMarks || index !== this.karaokeCueLine) {
      this.karaokeMarks = marks;
      this.karaokeCueLine = index;
      const line = lines[index];
      const seen = new Set();
      const chips = [];
      for (const a of line ? marks ?? [] : []) {
        if (a.time < line.start - 0.05 || a.time > line.end + 0.05) continue;
        for (const label of a.labels) {
          if (seen.has(label.id + label.text)) continue;
          seen.add(label.id + label.text);
          const chip = html("span", "practice-label-chip is-small", "");
          chip.style.setProperty("--label", label.colour);
          chip.append(html("span", "practice-label-icon", label.icon), html("span", "", label.text));
          chips.push(chip);
        }
      }
      this.karaokeCues.replaceChildren(...chips);
    }
    if (index !== this.karaokeLine) {
      this.karaokeLine = index;
      const line = lines[index];
      this.karaokeNow.replaceChildren(...(line ? line.words.map((w) => html("span", "practice-karaoke-word", `${w.text} `)) : []));
      this.karaokeNext.textContent = lines[index + 1]?.text ?? "";
      this.lyricLine = this.lyrics[this.karaokeLine]?.words.length ? Array.from(this.karaokeNow.children) : [];
      for (const row of this.lyricsList.children) row.classList?.remove("is-now");
      this.lyricsList.children[index]?.classList?.add("is-now");
    }
    const line = lines[index];
    if (!line) return;
    this.karaokeNow.classList.toggle("is-waiting", now < line.start);
    (this.lyricLine ?? []).forEach((span, i) => span.classList.toggle("is-sung", now >= line.words[i].start));
  }

  //==============================================================================
  applyState(state) {
    if (!state) return;
    if (typeof state.guideLevel === "number") {
      this.guideSlider.value = String(Math.round(state.guideLevel * 100));
      this.guideValue.textContent = state.guideLevel <= 0 ? "Off" : `${Math.round(state.guideLevel * 100)}%`;
    }
    if (typeof state.backingLevel === "number") {
      this.backingSlider.value = String(Math.round(state.backingLevel * 100));
      this.backingValue.textContent = state.backingLevel <= 0 ? "Off" : `${Math.round(state.backingLevel * 100)}%`;
    }
    if (typeof state.visualSync === "number") {
      this.syncSlider.value = String(state.visualSync);
      this.syncValue.textContent = `${state.visualSync} ms`;
    }
    this.setSong(state.song);
    if (state.job) this.showProgress(state.job);
    if (state.scores) this.onScore(state.scores);
  }

  setSong(song) {
    if (!song || !song.notes) {
      this.song = null;
    } else {
      const notes = [];
      for (let i = 0; i + 3 < song.notes.length; i += 4)
        notes.push({ start: song.notes[i], end: song.notes[i + 1], pitch: song.notes[i + 2], phrase: song.notes[i + 3] });
      const phrases = [];
      for (let i = 0; i + 1 < song.phrases.length; i += 2) phrases.push({ start: song.phrases[i], end: song.phrases[i + 1] });
      this.song = { ...song, notes, phrases };
    }
    if (song && "annotations" in song) this.labels.setAnnotations(song.annotations);
    else this.labels.match();
    if (song && "lyrics" in song) this.setLyrics(song.lyrics);
    if (!song) this.setLyrics([]);
    this.noteScores.clear();
    this.phraseScores.clear();
    this.trail = [];
    this.pass = 0;

    if (song && "sections" in song) this.sections = song.sections ?? null;
    if (!song) this.sections = null;
    this.songLabel.textContent = this.song ? this.song.name || "Song" : "No song yet";
    if (!this.song?.loop) this.songInfo.textContent = this.song
      ? `${this.song.key ? `${this.song.key} · ` : ""}${this.song.notes.length} notes in ${this.song.phrases.length} phrases · ${noteName(this.song.lowest)} to ${noteName(this.song.highest)}`
        + (this.song.hasBacking ? "" : " · voice only")
      : "Open a song and sing its melody";
    this.empty.hidden = Boolean(this.song);
    const loop = this.song?.loop;
    const shift = this.song?.shift;
    const whole = !loop && shift && (Math.abs(shift.speed - 1) > 0.001 || Math.abs(shift.semitones) > 0.004);
    this.loopBar.hidden = !loop;
    this.loopButton.textContent = loop ? "Whole song" : "Loop phrase";
    this.loopButton.classList.toggle("is-on", Boolean(loop));
    this.section.classList.toggle("is-looping", Boolean(loop));
    this.speedSelect.disabled = this.keySelect.disabled = this.centsSelect.disabled = !this.song;
    this.backingSlider.disabled = Boolean(this.song) && !this.song.hasBacking; // (a voice on its own has no music)
    this.updateQuality();
    const heard = shift?.pending && shift.target ? shift.target : shift;
    this.loopSpeed = loop ? loop.speed : heard?.speed ?? 1;
    this.loopKey = loop ? loop.semitones : heard?.semitones ?? 0;
    this.speedSelect.value = String(nearestSpeed(this.loopSpeed));
    const semis = Math.round(this.loopKey);
    this.keySelect.value = String(semis);
    this.centsSelect.value = String(Math.max(-50, Math.min(50, Math.round((this.loopKey - semis) * 10) * 10)));
    if (whole) this.songInfo.textContent = [this.song.key ? `${this.song.key} → ${transposeKey(this.song.key, shift.semitones)}` : "",
                                            ...describeShift(shift)].filter(Boolean).join(" · ");
    else if (loop) {
      const section = loop.section >= 0 && Array.isArray(this.sections) ? this.sections[loop.section] : null;
      const phrases = loop.lastPhrase > loop.phrase ? `phrases ${loop.phrase + 1}–${loop.lastPhrase + 1}` : loop.phrase >= 0 ? `phrase ${loop.phrase + 1}` : "no singing";
      const parts = [section ? `Looping ${section.name} (${phrases})` : `Looping phrase ${loop.phrase + 1}`];
      if (loop.speed < 0.999) parts.push(`${Math.round(loop.speed * 100)}% speed`);
      if (loop.semitones) parts.push(`${loop.semitones > 0 ? "+" : "−"}${Math.abs(loop.semitones)} st`);
      this.loopLabel.textContent = parts.join(" · ");
      this.nextWeak.hidden = this.weak.length < 2 || loop.section >= 0;
      this.report.hidden = true;
    }
    this.buildPhraseStrip();
    this.buildSectionStrip();
    this.updatePass();
    this.draw();
  }

  // The sections of the song as coloured blocks (their lengths to scale); click one to loop it.
  buildSectionStrip() {
    const strip = this.sectionStrip;
    strip.replaceChildren();
    strip.hidden = !this.song;
    if (!this.song) return;
    const looping = this.song.loop?.section ?? -1;
    if (!Array.isArray(this.sections) || !this.sections.length) {
      const finding = this.sections === "finding";
      const find = Object.assign(html("button", "text-button practice-sections-find", finding ? "Finding the sections…" : "Find the song's sections"),
                                 { type: "button", disabled: finding, title: "Song map: finds the intro, verses, choruses and bridge, so you can loop a whole section" });
      find.addEventListener("click", () => practice("sections"));
      strip.append(html("span", "practice-sections-label", "Sections"), find);
      return;
    }
    strip.append(html("span", "practice-sections-label", "Loop a section"));
    this.sections.forEach((section, i) => {
      const chip = Object.assign(html("button", `practice-section${i === looping ? " is-looping" : ""}`), { type: "button" });
      chip.style.flexGrow = String(Math.max(0.5, section.end - section.start));
      chip.style.setProperty("--section", section.colour);
      chip.title = `${section.name} · ${formatDuration(section.start)}, ${section.bars} bars. Click to loop it (speed and key as set).`;
      chip.append(html("span", "practice-section-letter", section.letter), html("span", "practice-section-name", section.name));
      chip.addEventListener("click", () => this.loopSection(i));
      strip.append(chip);
    });
  }

  loopSection(section) {
    if (section == null || section < 0) return;
    practice("loop", { section, speed: this.loopSpeed, semitones: this.loopKey });
  }

  showProgress(job) {
    this.progress.hidden = true;
    const was = !this.overlay.hidden;
    this.overlay.hidden = !job;
    if (!job) { this.jobStart = 0; return; }
    if (!was || !this.jobStart) this.jobStart = performance.now();
    this.overlayName.textContent = job.name || "Your song";
    // (downloading the model counts as loading it)
    const order = ["reading", "loading", "splitting", "listening"];
    const at = Math.max(0, order.indexOf(job.phase === "downloading" ? "loading" : job.phase));
    for (const item of this.overlaySteps.children) {
      const r = order.indexOf(item.dataset.phase);
      item.className = r < at ? "is-done" : r === at ? "is-now" : "";
    }
    const percent = Math.round(clamp(job.progress) * 100);
    this.overlayBar.firstChild.style.width = `${percent}%`;
    const seconds = (performance.now() - this.jobStart) / 1000;
    const left = job.progress > 0.05 ? seconds * (1 - job.progress) / job.progress : 0;
    this.overlayInfo.textContent = `${PHASES[job.phase] ?? "Preparing…"} ${percent}%${left > 3 ? ` · about ${Math.floor(left / 60)}:${String(Math.round(left) % 60).padStart(2, "0")} left` : ""}`;
    if (!was) this.overlayCancel.focus();
  }

  // A key or speed change: on its way (the part at the playhead first, so it's heard in a
  // moment), then the rest of the song filling in behind it.
  showShift(shift) {
    if (!shift) return;
    if (this.song) this.song.shift = shift;
    this.updateQuality();
    const busy = shift.pending || shift.progress < 1;
    this.shifting = busy;
    this.progress.hidden = !busy;
    if (!busy) return;
    const percent = `${Math.round(clamp(shift.progress) * 100)}%`;
    const target = shift.pending ? shift.target : shift;
    const what = describeShift(target ?? shift).join(", ") || "the original key and speed";
    this.progressText.textContent = shift.pending ? `Changing to ${what}…` : `Playing ${what}. Preparing the rest of the song… ${percent}`;
    this.progressCancel.hidden = !shift.pending;
    this.progressBar.firstChild.style.width = percent;
  }

  onPractice(event) {
    if (event.state === "preparing") {
      this.showProgress(event.job);
      this.setMessage("");
      return;
    }
    if (event.state === "sections") {
      this.sections = event.sections ?? null;
      if (event.error) this.setMessage(event.error, true);
      else if (Array.isArray(event.sections)) this.setMessage(event.sections.length ? "Click a section to loop it." : "No sections found in this song.");
      this.buildSectionStrip();
      return;
    }
    if (event.state === "annotations") {
      this.labels.setAnnotations(event.annotations);
      return;
    }
    if (event.state === "review") {
      this.review.onReview(event);
      return;
    }
    if (event.state === "rendering") {
      this.setMessage("Preparing the loop…");
      return;
    }
    if (event.state === "lyrics") {
      this.setLyrics(event.lyrics);
      if (!this.lyricsEditor.hidden) this.lyricsText.value = this.lyrics.map((l) => l.text).join("\n");
      this.setMessage(this.lyrics.length ? "Lyrics placed on the voice. Nudge any line that's off; it stays put from then on." : "");
      return;
    }
    if (event.state === "shifting") {
      this.showShift(event.shift);
      return;
    }
    if (event.song?.shift && (event.song.shift.pending || event.song.shift.progress < 1)) this.showShift(event.song.shift);
    else this.showProgress(null);
    if (event.state === "loop") {
      this.setSong(event.song);
      this.setMessage(event.song?.loop?.section >= 0 ? "Sing the section each time it comes round. Each phrase's score is the last time round."
                                                      : "Sing the phrase each time it comes round. Its score is the last time round.");
    } else if (event.state === "ready") {
      this.toggleLibrary(false);
      this.setSong(event.song);
      this.setMessage(event.quiet ? "" : event.fromCache ? "Ready (prepared before). Press play and sing."
                                                         : `Ready. Press play and sing.${event.note ? ` ${event.note}` : ""}`);
    } else if (event.state === "error") {
      this.setMessage(event.error, true);
    } else if (event.state === "cancelled") {
      this.setMessage("Cancelled.");
    }
  }

  setMessage(text, isError = false) {
    this.message.textContent = text ?? "";
    this.message.classList.toggle("is-error", isError);
  }

  onPitch(event) {
    this.clock = { time: event.time, playing: event.playing, at: performance.now() };
    this.midiNow = event.midi;
    if (typeof event.seconds === "number") this.songSeconds = event.seconds; // (the song's own length, without the takes)
    const chord = event.chord ?? "";
    if (this.chordChip.textContent !== chord) this.chordChip.textContent = chord;
    this.chordChip.hidden = !chord;
    const frames = event.frames ?? [];
    // Going back (a seek, "From the top"): what was sung after that point is forgotten.
    if (frames.length && this.trail.length && frames[0] < this.trail[this.trail.length - 1].time - 0.2)
      this.trail = this.trail.filter((f) => f.time < frames[0]);
    for (let i = 0; i + 1 < frames.length; i += 2) this.trail.push({ time: frames[i], midi: frames[i + 1] });
    const oldest = event.time - TRAIL_SECONDS;
    if (this.trail.length && (this.trail[0].time < oldest || this.trail[this.trail.length - 1].time > event.time + 1)) {
      this.trail = this.trail.filter((f) => f.time >= oldest && f.time <= event.time + 1);
    }
  }

  onScore(event) {
    if (!event) return;
    if (event.reset) {
      const from = event.from ?? 0;
      for (const [i] of this.noteScores) if (!this.song || this.song.notes[i]?.end > from) this.noteScores.delete(i);
      for (const [i] of this.phraseScores) if (!this.song || this.song.phrases[i]?.end > from) this.phraseScores.delete(i);
    }
    for (const note of event.notes ?? []) this.noteScores.set(note.i, note);
    for (const phrase of event.phrases ?? []) this.phraseScores.set(phrase.i, phrase);
    this.pass = event.pass ?? 0;
    this.updatePass();
    this.updatePhraseStrip();
  }

  updatePass() {
    const value = this.passLabel.querySelector(".practice-pass-value");
    const any = this.phraseScores.size > 0;
    value.textContent = any ? String(Math.round(this.pass)) : "–";
    this.passLabel.className = `practice-pass ${any ? scoreClass(this.pass) : ""}`;
  }

  buildPhraseStrip() {
    this.phraseStrip.replaceChildren();
    this.phraseChips = [];
    if (!this.song) return;
    this.song.phrases.forEach((phrase, i) => {
      const chip = Object.assign(html("button", "practice-phrase"), { type: "button" });
      chip.style.flexGrow = String(Math.max(0.6, phrase.end - phrase.start));
      chip.title = `Phrase ${i + 1} · ${formatDuration(phrase.start)}. Click to sing it again.`;
      chip.append(html("span", "practice-phrase-number", String(i + 1)), html("span", "practice-phrase-score"));
      chip.addEventListener("click", () => this.goTo(Math.max(0, phrase.start - 1.5)));
      this.phraseStrip.append(chip);
      this.phraseChips.push(chip);
    });
    this.updatePhraseStrip();
  }

  updatePhraseStrip() {
    (this.phraseChips ?? []).forEach((chip, i) => {
      const score = this.phraseScores.get(i);
      chip.className = `practice-phrase ${score?.scored ? scoreClass(score.score) : ""}`;
      chip.lastChild.textContent = score?.scored ? String(Math.round(score.score)) : "";
      if (score?.scored) {
        const lean = Math.abs(score.lean) >= 15 ? ` · ${score.lean > 0 ? "sharp" : "flat"} ${Math.round(Math.abs(score.lean))}¢` : "";
        const timing = Math.abs(score.timing) >= 0.08 ? ` · ${score.timing > 0 ? "late" : "early"} ${Math.round(Math.abs(score.timing) * 1000)} ms` : "";
        chip.title = `Phrase ${i + 1}: ${Math.round(score.score)} · ${score.notesInTune}/${score.notesSung} notes in tune${lean}${timing}. Click to sing it again.`;
      }
    });
  }

  loopPhrase(phrase) {
    if (phrase == null || phrase < 0) return;
    practice("loop", { phrase, speed: this.loopSpeed, semitones: this.loopKey });
  }

  // The pass report: score, its parts, the lean, a heat map over the song and the weak phrases.
  showReport(report, asked = false) {
    if (!report || !this.song) return;
    const r = this.report;
    r.replaceChildren();
    this.weak = report.looping ? this.weak : report.weak ?? [];

    const close = Object.assign(html("button", "mini practice-report-close", "×"), { type: "button", title: "Close" });
    close.addEventListener("click", () => { r.hidden = true; });
    const head = html("div", "practice-report-head");
    head.append(html("strong", "", report.looping ? "This time round" : "This pass"), close);
    r.append(head);

    if (!report.scored) {
      r.append(html("p", "practice-report-note", "Nothing scored yet: play the song and sing along."));
      r.hidden = !asked;
      return;
    }

    const big = html("div", `practice-report-score ${scoreClass(report.score)}`, String(Math.round(report.score)));
    const covered = html("small", "", report.looping ? "" : `${report.scored} of ${report.total} phrases`);
    const scoreRow = html("div", "practice-report-row");
    scoreRow.append(big, covered);
    if (!report.looping) {
      const see = Object.assign(html("button", "tool", "Review the take"), { type: "button", title: "Your pitch over the notes, with where to focus" });
      see.addEventListener("click", () => this.review.show(true));
      scoreRow.append(see);
    }
    r.append(scoreRow);

    for (const [label, value, hint] of [["Pitch", report.pitch, "how close to the notes"],
                                        ["Timing", report.timing, "coming in with the music"],
                                        ["Steadiness", report.steady, "holding notes without drifting"]]) {
      const row = html("div", "practice-meter");
      row.title = hint;
      const track = html("div", "practice-meter-track");
      const fill = html("div", `practice-meter-fill ${scoreClass(value * 100)}`);
      fill.style.width = `${Math.round(clamp(value) * 100)}%`;
      track.append(fill);
      row.append(html("span", "", label), track, html("span", "practice-meter-value", String(Math.round(value * 100))));
      r.append(row);
    }

    const tips = [];
    if (Math.abs(report.lean) >= 12) tips.push(`You leaned ${Math.round(Math.abs(report.lean))} cents ${report.lean > 0 ? "sharp" : "flat"} on average.`);
    else tips.push("No lean: you sat in the middle of the notes.");
    if (Math.abs(report.timingSeconds) >= 0.06) tips.push(`You came in ${Math.round(Math.abs(report.timingSeconds) * 1000)} ms ${report.timingSeconds > 0 ? "late" : "early"} on average.`);
    r.append(html("p", "practice-report-note", tips.join(" ")));

    // Heat map: every phrase where it is in the song, coloured by its score.
    if (!report.looping) {
      const heat = html("div", "practice-heat");
      const length = Math.max(1, ...this.song.phrases.map((p) => p.end));
      const byIndex = new Map((report.phrases ?? []).map((p) => [p.i, p]));
      this.song.phrases.forEach((phrase, i) => {
        const score = byIndex.get(i);
        const cell = Object.assign(html("button", `practice-heat-cell ${score ? scoreClass(score.score) : ""}`), { type: "button" });
        cell.style.left = `${(phrase.start / length) * 100}%`;
        cell.style.width = `${Math.max(0.6, ((phrase.end - phrase.start) / length) * 100)}%`;
        cell.title = `Phrase ${i + 1}${score ? `: ${Math.round(score.score)}` : ": not sung"}`;
        cell.addEventListener("click", () => this.goTo(Math.max(0, phrase.start - 1.5)));
        heat.append(cell);
      });
      r.append(heat);
    }

    if (!report.looping && this.weak.length) {
      r.append(html("div", "practice-report-sub", "Worth another go"));
      for (const i of this.weak) {
        const p = byPhrase(report, i);
        const row = html("div", "practice-weak");
        const what = [];
        if (p && Math.abs(p.lean) >= 15) what.push(`${p.lean > 0 ? "sharp" : "flat"} ${Math.round(Math.abs(p.lean))}¢`);
        if (p && Math.abs(p.timing) >= 0.08) what.push(`${p.timing > 0 ? "late" : "early"} ${Math.round(Math.abs(p.timing) * 1000)} ms`);
        if (p && p.coverage < 0.6) what.push("parts not sung");
        const loopButton = Object.assign(html("button", "tool is-accent", "Repeat phrase"), { type: "button" });
        loopButton.addEventListener("click", () => this.loopPhrase(i));
        row.append(html("span", `practice-weak-score ${scoreClass(p?.score ?? 0)}`, String(Math.round(p?.score ?? 0))),
                   html("span", "practice-weak-name", `Phrase ${i + 1}${what.length ? ` · ${what.join(", ")}` : ""}`), loopButton);
        r.append(row);
      }
      const options = html("div", "practice-report-options");
      const speed = html("label", "", "Repeat at ");
      const speedCopy = select([[1, "100%"], [0.9, "90%"], [0.75, "75%"], [0.6, "60%"], [0.5, "50%"]], this.loopSpeed);
      speedCopy.addEventListener("change", () => { this.loopSpeed = Number(speedCopy.value); this.speedSelect.value = speedCopy.value; });
      speed.append(speedCopy);
      const key = html("label", "", "in ");
      const keyCopy = select([-5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5].map((k) => [k, k === 0 ? "the original key" : `${k > 0 ? "+" : "−"}${Math.abs(k)} st`]), this.loopKey);
      keyCopy.addEventListener("change", () => { this.loopKey = Number(keyCopy.value); this.keySelect.value = keyCopy.value; this.centsSelect.value = "0"; });
      key.append(keyCopy);
      options.append(speed, key);
      r.append(options);
    } else if (!report.looping) {
      r.append(html("p", "practice-report-note", "Every phrase scored 75 or more. Try it in another key, or record a take."));
    }

    r.hidden = false;
  }

  // Back to the start and play, after the count-in when it's on.
  async startFromTop() {
    const token = ++this.countToken;
    await transport("stop");
    await practice("reset");
    const first = this.song?.notes?.[0];
    if (this.countIn > 0 && first) {
      this.readyText.textContent = `Get ready · first note ${noteName(first.pitch)}`;
      this.ready.hidden = false;
      for (let i = this.countIn; i > 0; --i) {
        this.readyNumber.textContent = String(i);
        await new Promise((resolve) => setTimeout(resolve, 1000));
        if (token !== this.countToken) return; // (clicked, or started again)
      }
      this.ready.hidden = true;
    }
    transport("play");
  }

  goTo(seconds) {
    transport("seek", seconds);
    if (!this.clock.playing) transport("play");
  }

  onStageClick(event) {
    if (!this.song || event.button !== 0) return;
    const box = this.stage.getBoundingClientRect();
    const t = this.now() + ((event.clientX - box.left) / box.width - PLAYHEAD) * SECONDS_SHOWN;
    const phrase = this.song.phrases.findIndex((p) => t >= p.start - 0.3 && t <= p.end + 0.3);
    if (phrase >= 0) this.goTo(Math.max(0, this.song.phrases[phrase].start - 1.5));
  }

  // The song time now, run on between the engine's 30 Hz updates so the lane scrolls smoothly.
  now() {
    const { time, playing, at } = this.clock;
    return playing ? time + Math.min(0.1, (performance.now() - at) / 1000) : time;
  }

  // The target sung at `time` (or the nearest one within half a second), for folding the trail.
  targetAt(time) {
    if (!this.song) return 0;
    let best = 0, distance = 0.5;
    for (const note of this.song.notes) {
      if (note.start - 0.5 > time) break;
      const d = time < note.start ? note.start - time : time > note.end ? time - note.end : 0;
      if (d <= distance) { best = note.pitch; distance = d; if (d === 0) break; }
    }
    return best;
  }

  //==============================================================================
  draw() {
    const ratio = window.devicePixelRatio || 1;
    const width = Math.max(1, Math.round(this.stage.clientWidth * ratio));
    const height = Math.max(1, Math.round(this.stage.clientHeight * ratio));
    if (this.canvas.width !== width) this.canvas.width = width;
    if (this.canvas.height !== height) this.canvas.height = height;
    const g = this.canvas.getContext("2d");
    g.clearRect(0, 0, width, height);
    this.drawLyrics(this.now());
    if (!this.song) { this.tuner.hidden = true; return; }

    const css = getComputedStyle(this.section);
    const color = (name, fallback) => css.getPropertyValue(name).trim() || fallback;
    const good = color("--good", "#3fd9c6"), close = color("--close", "#ffc94d"), off = color("--off", "#ff7a90");
    const target = color("--target", "#8c7bff"), line = color("--line", "#242a37"), faint = color("--faint", "#566077");

    // Pitch range: the song's notes with room around them.
    const middle = (this.song.lowest + this.song.highest) / 2;
    const span = Math.max(14, this.song.highest - this.song.lowest + 6);
    const top = middle + span / 2;
    const rowHeight = height / span;
    const y = (midi) => (top - midi) * rowHeight;
    const now = this.now();
    const pxPerSecond = width / SECONDS_SHOWN;
    const x = (t) => (PLAYHEAD + (t - now) / SECONDS_SHOWN) * width;
    const from = now - PLAYHEAD * SECONDS_SHOWN, to = from + SECONDS_SHOWN;

    // Semitone rows, C rows stronger, with their names: the same every frame, so drawn once
    // per size and range (fullscreen redraws about four times the pixels).
    const key = `${width}x${height}:${top}:${span}:${line}:${faint}`;
    if (this.rowsKey !== key) {
      this.rowsKey = key;
      this.rowsLayer ??= document.createElement("canvas");
      this.rowsLayer.width = width;
      this.rowsLayer.height = height;
      const r = this.rowsLayer.getContext("2d");
      r.font = `${10 * ratio}px ui-monospace, Menlo, monospace`;
      r.textBaseline = "middle";
      for (let m = Math.ceil(top - span); m <= Math.floor(top); ++m) {
        const isC = ((m % 12) + 12) % 12 === 0;
        const black = [1, 3, 6, 8, 10].includes(((m % 12) + 12) % 12);
        if (black) {
          r.fillStyle = "rgba(255,255,255,0.025)";
          r.fillRect(0, y(m) - rowHeight / 2, width, rowHeight);
        }
        if (isC) {
          r.fillStyle = line;
          r.fillRect(0, y(m) + rowHeight / 2, width, ratio);
          r.fillStyle = faint;
          r.fillText(noteName(m), 6 * ratio, y(m));
        }
      }
    }
    g.drawImage(this.rowsLayer, 0, 0);

    // Phrase spans behind the notes.
    g.fillStyle = "rgba(140,123,255,0.05)";
    for (const p of this.song.phrases) if (p.end >= from && p.start <= to) g.fillRect(x(p.start), 0, (p.end - p.start) * pxPerSecond, height);

    // Target notes: coloured by their score once sung.
    const barHeight = Math.max(4 * ratio, rowHeight * 0.72);
    this.song.notes.forEach((note, i) => {
      if (note.end < from || note.start > to) return;
      const score = this.noteScores.get(i);
      const current = now >= note.start && now < note.end;
      g.globalAlpha = score ? 0.9 : current ? 0.95 : 0.55;
      g.fillStyle = score ? (score.sung ? (score.score >= 80 ? good : score.score >= 55 ? close : off) : faint) : target;
      const left = x(note.start), w = Math.max(2 * ratio, (note.end - note.start) * pxPerSecond - ratio);
      roundRect(g, left, y(note.pitch) - barHeight / 2, w, barHeight, Math.min(barHeight / 2, 5 * ratio));
      if (current) {
        g.globalAlpha = 1;
        g.strokeStyle = "rgba(255,255,255,0.85)";
        g.lineWidth = 1.5 * ratio;
        g.stroke();
      }
    });
    g.globalAlpha = 1;

    // Your pitch, folded to the octave of the note it was aiming for.
    g.lineWidth = 3 * ratio;
    g.lineCap = "round";
    let previous = null;
    for (const f of this.trail) {
      if (f.time < from || f.time > now + 0.05 || f.midi <= 0) { previous = null; continue; }
      const aim = this.targetAt(f.time);
      const midi = aim ? foldToOctave(f.midi, aim) : foldToOctave(f.midi, middle);
      const cents = aim ? Math.abs(midi - aim) * 100 : 999;
      const point = { x: x(f.time), y: y(midi), color: cents <= IN_TUNE ? good : cents <= CLOSE ? close : "rgba(233,236,244,0.8)" };
      if (previous && point.x - previous.x < 6 * ratio && Math.abs(point.y - previous.y) < 3 * rowHeight) {
        g.strokeStyle = point.color;
        g.beginPath();
        g.moveTo(previous.x, previous.y);
        g.lineTo(point.x, point.y);
        g.stroke();
      }
      previous = point;
    }

    this.lastLayout = { top, rowHeight, ratio };
    this.labels.draw(g, { x, y, pxPerSecond, barHeight, from, to, ratio, width });

    // The playhead.
    g.fillStyle = "rgba(255,255,255,0.35)";
    g.fillRect(Math.round(PLAYHEAD * width), 0, ratio, height);

    // The tuner by the playhead: your note now and how far off the target it is.
    const aim = this.targetAt(now);
    if (this.midiNow > 0) {
      const midi = aim ? foldToOctave(this.midiNow, aim) : this.midiNow;
      const cents = aim ? Math.round((midi - aim) * 100) : 0;
      this.tuner.hidden = false;
      this.tuner.style.top = `${clamp(y(aim ? midi : foldToOctave(midi, middle)) / ratio, 10, this.stage.clientHeight - 10)}px`;
      this.tuner.style.left = `${PLAYHEAD * this.stage.clientWidth}px`;
      this.tuner.textContent = aim ? `${noteName(this.midiNow)} ${cents > 0 ? "+" : ""}${cents}¢` : noteName(this.midiNow);
      this.tuner.className = `practice-tuner ${aim ? (Math.abs(cents) <= IN_TUNE ? "is-good" : Math.abs(cents) <= CLOSE ? "is-close" : "is-off") : ""}`;
    } else {
      this.tuner.hidden = true;
    }
  }
}

function select(options, value) {
  const element = Object.assign(document.createElement("select"), { className: "dropdown" });
  for (const [v, label] of options) element.append(Object.assign(document.createElement("option"), { value: String(v), textContent: label }));
  element.value = String(value);
  return element;
}

const byPhrase = (report, i) => (report.phrases ?? []).find((p) => p.i === i);

function roundRect(g, x, y, w, h, r) {
  g.beginPath();
  g.moveTo(x + r, y);
  g.arcTo(x + w, y, x + w, y + h, r);
  g.arcTo(x + w, y + h, x, y + h, r);
  g.arcTo(x, y + h, x, y, r);
  g.arcTo(x, y, x + w, y, r);
  g.closePath();
  g.fill();
}
