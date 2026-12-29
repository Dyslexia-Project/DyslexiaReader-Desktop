import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import vm from "node:vm";

const root = new URL("../assets/linux-reader/", import.meta.url);
const html = await readFile(new URL("index.html", root), "utf8");
const css = await readFile(new URL("reader.css", root), "utf8");
const script = await readFile(new URL("reader.js", root), "utf8");
const context = { window: {} };

new vm.Script(script, { filename: "reader.js" }).runInNewContext(context);
const ui = context.window.ReaderUiInternals;

assert.ok(ui);
assert.match(html, /Content-Security-Policy/u);
assert.match(html, /default-src 'none'/u);
assert.doesNotMatch(html, /<script[^>]+src=["']https?:/iu);
assert.doesNotMatch(html, /<link[^>]+href=["']https?:/iu);
assert.match(html, /id="reading-content"/u);
assert.match(html, /id="focus-button"/u);
assert.match(html, /id="cloud-extract-button"/u);
assert.match(html, /only after you confirm the upload/u);
assert.match(css, /#fffdd0/iu);
assert.match(css, /#f4ecd8/iu);
assert.match(css, /#121212/iu);
assert.match(css, /:focus-visible/u);
assert.match(css, /--line-width/u);
assert.match(css, /min-height: 44px/u);
assert.match(css, /\.sentence-highlight/u);
assert.match(css, /\.word-highlight/u);
assert.match(css, /\.reconstructed-word-chip/u);
assert.match(css, /--word-highlight-text/u);

assert.equal(ui.clamp(80, 14, 48), 48);
assert.equal(ui.clamp(Number.NaN, 0, 1), 0);
const escapedMarkup = ui.bionicMarkup("<script>");
assert.match(escapedMarkup, /&lt;/u);
assert.match(escapedMarkup, /&gt;/u);
assert.doesNotMatch(escapedMarkup, /<script/iu);
assert.match(ui.bionicMarkup("reader"), /<strong>rea<\/strong>/u);
assert.doesNotMatch(ui.bionicMarkup("of"), /<strong>/u);
assert.match(ui.bionicMarkup("e\u0301lan"), /<strong>e\u0301l<\/strong>/u);
const reconstructed = ui.renderDocumentMarkup(
  "A comprehensible sentence.",
  [{
    start: 2,
    length: 14,
    literalText: "compre-\nhensible",
    reconstructedText: "comprehensible"
  }],
  { sentence: { start: 0, length: 26 },
    word: { start: 2, length: 14 } },
  true
);
assert.match(reconstructed, /class="sentence-highlight"/u);
assert.match(reconstructed, /class="word-highlight"/u);
assert.match(reconstructed, /class="reconstructed-word-chip"/u);
assert.match(reconstructed, /tabindex="0"/u);
assert.match(reconstructed, /Original OCR fragments: compre-\nhensible/u);
assert.match(reconstructed, /<strong>comp/u);
const escapedChip = ui.renderDocumentMarkup("word", [{
  start: 0,
  length: 4,
  literalText: "<script>",
  reconstructedText: "word"
}]);
assert.doesNotMatch(escapedChip, /title="<script>/u);
assert.match(escapedChip, /&lt;script&gt;/u);
assert.equal(ui.validateProfile({
  ...ui.DEFAULT_PROFILE,
  fontSizePt: 99,
  lineWidthCh: 12
}).fontSizePt, 48);
assert.equal(ui.validateProfile({
  ...ui.DEFAULT_PROFILE,
  fontSizePt: 99,
  lineWidthCh: 12
}).lineWidthCh, 35);
assert.throws(() => ui.validateProfile({
  ...ui.DEFAULT_PROFILE,
  fontFamily: "untrusted-font"
}), /Unsupported reading profile/u);

// The shared UI's macOS action dispatcher uses only the native bridge and
// passes clipboard/file contents through the same safe document renderer.
const calls = [];
const imported = [];
const statuses = [];
let selectedPath = "";
let chosenPath = "/tmp/română.txt";
let failClipboard = false;
let releaseCapture;
const action = ui.createMacAction({
  bridge: async (name, payload) => {
    calls.push([name, payload]);
    if (name === "reader-read-clipboard") {
      if (failClipboard) throw new Error("Clipboard does not contain text");
      return { text: "Română: șțăâî", reconstructedWords: [] };
    }
    if (name === "reader-choose-file") return { path: chosenPath };
    if (name === "reader-open-file") return { text: "Local file", reconstructedWords: [] };
    if (name === "reader-show-window") return {};
    throw new Error("Unexpected bridge command");
  },
  captureText: () => new Promise(resolve => { releaseCapture = resolve; }),
  setDocument: value => imported.push(value),
  setStatus: value => statuses.push(value),
  setPath: value => { selectedPath = value; }
});
await action("clipboard");
assert.equal(imported.at(-1).text, "Română: șțăâî");
await action("open");
assert.equal(selectedPath, chosenPath);
assert.equal(calls.at(-1)[0], "reader-open-file");
assert.equal(calls.at(-1)[1].mode, "offline-local");
assert.equal(imported.at(-1).text, "Local file");
chosenPath = "";
await action("open");
assert.equal(calls.at(-1)[0], "reader-choose-file");
const capture = action("capture");
const count = calls.length;
await action("clipboard");
assert.equal(calls.length, count);
assert.match(statuses.at(-1), /in progress/u);
releaseCapture();
await capture;
assert.equal(calls.at(-1)[0], "reader-show-window");
failClipboard = true;
const beforeError = imported.length;
await action("clipboard");
assert.equal(imported.length, beforeError);
assert.match(statuses.at(-1), /Clipboard does not contain text/u);
const beforeUnknown = calls.length;
await action("unknown");
assert.equal(calls.length, beforeUnknown);

// Verify pagination, word syllable bar, PKCE account controls, and opt-in local study mode.
assert.match(html, /id="pagination-bar"/u);
assert.match(html, /id="prev-page-button"/u);
assert.match(html, /id="next-page-button"/u);
assert.match(html, /id="word-insight-bar"/u);
assert.match(html, /id="pkce-signin-button"/u);
assert.match(html, /id="sync-profile-button"/u);
assert.match(html, /id="study-optin"/u);
assert.match(html, /id="export-study-button"/u);
assert.equal(ui.COMMANDS.setPage, "reader-set-page");
assert.equal(ui.COMMANDS.wordSyllables, "word-syllables");
assert.equal(ui.COMMANDS.authStartPkce, "auth-start-pkce");
assert.equal(ui.COMMANDS.profileSync, "profile-sync");

const recorder = ui.createUsabilityStudyRecorder();
assert.equal(recorder.isEnabled(), false);
recorder.record("ignored_while_off", { fontSizePt: 22 });
assert.equal(recorder.snapshot().eventCount, 0);
recorder.setEnabled(true);
recorder.record("profile_saved", {
  fontFamily: "Lexend",
  fontSizePt: 24,
  theme: "sepia",
  secretDocumentText: "MUST NOT BE STORED"
});
const studySnap = recorder.snapshot();
assert.equal(studySnap.piiIncluded, false);
assert.equal(studySnap.documentTextIncluded, false);
assert.equal(studySnap.eventCount, 2);
assert.equal(studySnap.events[1].meta.secretDocumentText, undefined);
assert.equal(studySnap.events[1].meta.fontFamily, "Lexend");

console.log("linux_reader_ui_smoke: all checks passed");
