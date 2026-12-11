// Projects: MicFX has two kinds, Live projects (the live sound: effects, scenes, macros,
// sing-along rows) and DAW projects (tracks, clips, mixer). One is open at a time. This
// is the start screen that lists the recent ones (opened at launch, and when you switch
// between Live and DAW), plus the "save changes?" question before one is left.
import * as Juce from "./juce/index.js";
import { html } from "./widgets.js";

const nativeDaw = Juce.getNativeFunction("daw");
const KINDS = { live: "Live", daw: "DAW" };

function ago(ms) {
  const minutes = Math.max(0, Math.round((Date.now() - ms) / 60000));
  if (minutes < 1) return "just now";
  if (minutes < 60) return `${minutes} min ago`;
  const hours = Math.round(minutes / 60);
  if (hours < 24) return `${hours} h ago`;
  const days = Math.round(hours / 24);
  return days < 31 ? `${days} day${days === 1 ? "" : "s"} ago` : new Date(ms).toLocaleDateString();
}

// A small dialog with up to three answers. Resolves with the pressed key, or "cancel".
function ask(title, text, answers) {
  return new Promise((resolve) => {
    const backdrop = html("div", "projects-backdrop");
    const dialog = html("div", "projects-dialog projects-ask");
    dialog.setAttribute("role", "alertdialog");
    dialog.setAttribute("aria-modal", "true");
    const buttons = html("div", "projects-ask-buttons");
    const done = (value) => { backdrop.remove(); document.removeEventListener("keydown", key, true); resolve(value); };
    const key = (event) => {
      if (event.key === "Escape") { event.stopPropagation(); done("cancel"); }
    };
    for (const [id, label, accent] of answers) {
      const b = html("button", "tool" + (accent ? " is-accent" : ""), label);
      b.type = "button";
      b.addEventListener("click", () => done(id));
      buttons.append(b);
    }
    dialog.append(html("h2", "", title), html("p", "", text), buttons);
    backdrop.append(dialog);
    document.body.append(backdrop);
    document.addEventListener("keydown", key, true);
    buttons.lastElementChild?.focus();
  });
}

export function createProjects({ isDaw, session, recording }) {
  let overlay = null;

  // Whether the open project has changes that aren't kept: a DAW project with edits, or
  // a DAW session that was never saved but has something in it. A Live project is kept
  // as it goes (autosave), so it never asks.
  const unsaved = () => {
    const s = session();
    if (!isDaw() || !s?.available) return false;
    if (s.project.open) return Boolean(s.project.dirty);
    return s.tracks.some((t) => t.clips.length > 0);
  };

  // Before the open project is closed: asks to save when it has unsaved changes. Resolves
  // true to go on, false when you chose to stay.
  const leave = async () => {
    if (recording()) {
      const answer = await ask("Stop the recording?", "A recording is in progress. Moving to another project stops it.",
        [["cancel", "Keep recording"], ["go", "Stop and go on", true]]);
      if (answer !== "go") return false;
    }
    if (!unsaved()) return true;
    const s = session();
    const answer = await ask(`Save "${s.project.open ? s.project.name : "Untitled"}"?`,
      "It has changes that aren't saved yet.",
      [["cancel", "Cancel"], ["discard", "Don't save"], ["save", "Save", true]]);
    if (answer === "cancel") return false;
    if (answer === "save") {
      const result = await nativeDaw("save");
      if (result?.ok === false || (!s.project.open && result?.cancelled)) return false;
    }
    return true;
  };

  const close = () => { overlay?.remove(); overlay = null; };

  // Runs a native step that opens or makes a project, closing the start screen when it worked.
  const run = async (command, args) => {
    if (!(await leave())) return;
    const result = await nativeDaw(command, args ?? {});
    if (result?.cancelled) return;
    if (result?.ok === false || result?.error) {
      toastError(result.error || "Couldn't open that project.");
      return;
    }
    close();
  };

  const toastError = (text) => {
    const line = overlay?.querySelector(".projects-error");
    if (line) { line.textContent = text; line.hidden = false; }
  };

  // The start screen. `only`: "live" or "daw" (switching), or null for both (launch, File menu).
  const show = async (only = null, { launch = false } = {}) => {
    close();
    const info = (await nativeDaw("projects")) ?? { recent: [], current: {} };
    if (launch && info.recent.length === 0) return; // a first run has nothing to list: the welcome tour shows instead
    overlay = html("div", "projects-backdrop");
    const dialog = html("div", "projects-dialog");
    dialog.setAttribute("role", "dialog");
    dialog.setAttribute("aria-modal", "true");
    dialog.setAttribute("aria-label", "Projects");

    const title = only ? `Open a ${KINDS[only]} project` : "Recent projects";
    const sub = only === "daw" ? "A DAW project has tracks, clips and a mixer. Your Live project is saved and closed."
      : only === "live" ? "A Live project is your live sound: effects, scenes and macros. Your DAW project is closed."
      : "Pick up where you left off, or start something new.";
    const head = html("div", "projects-head");
    head.append(html("h2", "", title), html("p", "", sub));

    const list = html("div", "projects-list");
    const recent = info.recent.filter((r) => !only || r.type === only);
    if (recent.length === 0) list.append(html("p", "projects-empty", only ? `No recent ${KINDS[only]} projects yet.` : "No recent projects yet."));
    for (const r of recent) {
      const row = html("button", "projects-row");
      row.type = "button";
      row.title = r.path;
      const badge = html("span", `projects-kind is-${r.type}`, KINDS[r.type]);
      const name = html("span", "projects-name", r.name);
      const when = html("span", "projects-when", r.current ? "open now" : ago(r.modified));
      row.append(badge, name, when);
      if (r.current) row.disabled = true;
      row.addEventListener("click", () => run("openAny", { path: r.path }));
      list.append(row);
    }

    const actions = html("div", "projects-actions");
    const add = (text, hint, onClick, accent) => {
      const b = html("button", "tool" + (accent ? " is-accent" : ""), text);
      b.type = "button";
      b.title = hint;
      b.addEventListener("click", onClick);
      actions.append(b);
    };
    if (only !== "daw") add("New Live project", "A fresh live sound, kept in a .micfxlive file", () => run("newLive"), only === "live");
    if (only !== "live") add("New DAW project", "A project folder with tracks, clips and a mixer", () => run("new"), only === "daw");
    add("Open…", "Pick a project from disk", () => run("browseProject", { type: only ?? "" }));
    const spacer = html("span", "projects-spacer");
    actions.append(spacer);
    const cancel = html("button", "tool", launch ? "Continue without a project" : "Cancel");
    cancel.type = "button";
    cancel.addEventListener("click", close);
    actions.append(cancel);

    const error = html("p", "projects-error");
    error.hidden = true;
    dialog.append(head, list, error, actions);
    overlay.append(dialog);
    overlay.addEventListener("pointerdown", (event) => { if (event.target === overlay) close(); });
    document.body.append(overlay);
    const first = list.querySelector(".projects-row:not(:disabled)") ?? actions.querySelector(".is-accent") ?? actions.firstElementChild;
    first?.focus();
  };

  document.addEventListener("keydown", (event) => {
    if (event.key === "Escape" && overlay) { event.stopPropagation(); close(); }
  }, true);

  return {
    show,
    // Switching: Live → DAW shows the DAW projects, and the other way round.
    switchTo: (toDaw) => show(toDaw ? "daw" : "live"),
    // Live's File menu and keys (the DAW screen has its own).
    liveCommand: async (command) => {
      if (command === "new") return run("newLive");
      if (command === "open") return show("live");
      if (command === "save") return nativeDaw("saveLive");
      if (command === "saveAs") return nativeDaw("saveLiveAs");
    },
    isOpen: () => Boolean(overlay),
  };
}
