"use strict";

(() => {
  const DEFAULT_PROFILE = Object.freeze({
    schemaVersion: 1,
    fontFamily: "Lexend",
    fontSizePt: 20,
    letterSpacingEm: 0.02,
    wordSpacingEm: 0.1,
    lineHeight: 1.6,
    lineWidthCh: 65,
    theme: "warm-cream",
    aids: Object.freeze({
      bionicReading: false,
      readingRuler: false,
      bimodalHighlighting: true
    })
  });

  const FONTS = new Set(["Lexend", "Atkinson Hyperlegible", "OpenDyslexic"]);
  const THEMES = new Set(["warm-cream", "sepia", "dark-high-contrast"]);
  const graphemeSegmenter = typeof Intl.Segmenter === "function"
    ? new Intl.Segmenter(undefined, { granularity: "grapheme" })
    : null;
  const COMMANDS = Object.freeze({
    state: "reader-get-state",
    capture: "reader-capture",
    openImage: "reader-open-image",
    openFile: "reader-open-file",
    chooseFile: "reader-choose-file",
    saveProfile: "reader-save-profile",
    setFocus: "reader-set-focus",
    setPage: "reader-set-page",
    wordSyllables: "word-syllables",
    authGetSession: "auth-get-session",
    authStartPkce: "auth-start-pkce",
    authSignOut: "auth-sign-out",
    profileSync: "profile-sync",
    voices: "speech-get-voices",
    speechStart: "speech-start",
    speechPause: "speech-pause",
    speechResume: "speech-resume",
    speechStop: "speech-stop",
    speechRate: "speech-set-rate",
    speechStatus: "speech-get-status"
  });

  function clamp(value, minimum, maximum) {
    const number = Number(value);
    if (!Number.isFinite(number)) {
      return minimum;
    }
    return Math.min(maximum, Math.max(minimum, number));
  }

  function escapeHtml(text) {
    return String(text).replace(/[&<>"']/g, (character) => ({
      "&": "&amp;",
      "<": "&lt;",
      ">": "&gt;",
      "\"": "&quot;",
      "'": "&#39;"
    })[character]);
  }

  function bionicMarkup(text) {
    return String(text).split(/(\s+)/u).map((token) => {
      if (!token || /^\s+$/u.test(token)) {
        return escapeHtml(token);
      }
      const word = token.match(/^([^\p{L}\p{M}]*)([\p{L}\p{M}]+)(.*)$/u);
      if (!word || graphemeSegmenter === null) {
        return escapeHtml(token);
      }
      const graphemes = [...graphemeSegmenter.segment(word[2])];
      if (graphemes.length < 3) {
        return escapeHtml(token);
      }
      const emphasisLength = Math.ceil(graphemes.length * 0.4);
      const emphasis = graphemes.slice(0, emphasisLength)
        .map((grapheme) => grapheme.segment).join("");
      const remainder = word[2].slice(emphasis.length) + word[3];
      return `<span>${escapeHtml(word[1])}<strong>${escapeHtml(emphasis)}</strong>${escapeHtml(remainder)}</span>`;
    }).join("");
  }

  function validRange(range, textLength) {
    if (!range || !Number.isInteger(range.start) ||
        !Number.isInteger(range.length) || range.start < 0 ||
        range.length <= 0 || range.start + range.length > textLength) {
      return null;
    }
    return { start: range.start, end: range.start + range.length };
  }

  function renderDocumentMarkup(text, reconstructedWords = [],
                                highlights = {}, bionic = false) {
    const source = String(text);
    const sentence = validRange(highlights.sentence, source.length);
    const word = validRange(highlights.word, source.length);
    const candidates = [];
    for (const candidate of reconstructedWords) {
      const range = validRange(candidate, source.length);
      if (!range || typeof candidate.literalText !== "string" ||
          typeof candidate.reconstructedText !== "string" ||
          !candidate.reconstructedText) {
        continue;
      }
      candidates.push({ ...range, literalText: candidate.literalText,
        reconstructedText: candidate.reconstructedText });
    }
    candidates.sort((left, right) => left.start - right.start);
    const chips = [];
    for (const candidate of candidates) {
      if (chips.length === 0 || candidate.start >= chips[chips.length - 1].end) {
        chips.push(candidate);
      }
    }

    const boundaries = new Set([0, source.length]);
    for (const range of [sentence, word]) {
      if (range) {
        boundaries.add(range.start);
        boundaries.add(range.end);
      }
    }
    for (const chip of chips) {
      boundaries.add(chip.start);
      boundaries.add(chip.end);
    }
    const positions = [...boundaries]
      .filter((position) => !chips.some((chip) =>
        position > chip.start && position < chip.end))
      .sort((left, right) => left - right);
    let markup = "";
    let chipIndex = 0;
    for (let index = 0; index + 1 < positions.length; index += 1) {
      const start = positions[index];
      const end = positions[index + 1];
      if (end <= start) {
        continue;
      }
      const chip = chips[chipIndex];
      let rendered;
      if (chip && chip.start === start && chip.end === end) {
        const label = chip.reconstructedText;
        rendered = `<button type="button" class="reconstructed-word-chip" contenteditable="false" tabindex="0" data-literal="${escapeHtml(chip.literalText)}" data-reconstructed="${escapeHtml(label)}" data-showing-literal="false" title="Original OCR fragments: ${escapeHtml(chip.literalText)}" aria-label="Reconstructed word ${escapeHtml(label)}. Original fragments: ${escapeHtml(chip.literalText)}">${bionic ? bionicMarkup(label) : escapeHtml(label)}</button>`;
        chipIndex += 1;
      } else {
        const segment = source.slice(start, end);
        rendered = bionic ? bionicMarkup(segment) : escapeHtml(segment);
      }
      if (word && start >= word.start && end <= word.end) {
        rendered = `<span class="word-highlight">${rendered}</span>`;
      }
      if (sentence && start >= sentence.start && end <= sentence.end) {
        rendered = `<span class="sentence-highlight">${rendered}</span>`;
      }
      markup += rendered;
    }
    return markup;
  }

  function validateProfile(profile) {
    if (!profile || profile.schemaVersion !== 1 ||
        !FONTS.has(profile.fontFamily) || !THEMES.has(profile.theme) ||
        !profile.aids || typeof profile.aids !== "object") {
      throw new Error("Unsupported reading profile.");
    }
    return {
      schemaVersion: 1,
      fontFamily: profile.fontFamily,
      fontSizePt: clamp(profile.fontSizePt, 14, 48),
      letterSpacingEm: clamp(profile.letterSpacingEm, 0, 0.2),
      wordSpacingEm: clamp(profile.wordSpacingEm, 0, 0.5),
      lineHeight: clamp(profile.lineHeight, 1, 2.5),
      lineWidthCh: Math.round(clamp(profile.lineWidthCh, 35, 100)),
      theme: profile.theme,
      aids: {
        bionicReading: Boolean(profile.aids.bionicReading),
        readingRuler: Boolean(profile.aids.readingRuler),
        bimodalHighlighting: Boolean(profile.aids.bimodalHighlighting)
      }
    };
  }

  async function bridge(command, payload = {}) {
    if (typeof window.readerBridge !== "function") {
      throw new Error("The native desktop bridge is unavailable.");
    }
    const response = await window.readerBridge(command, payload);
    if (!response || response.ok !== true) {
      throw new Error(response?.error || "The desktop request failed.");
    }
    return response.result;
  }

  function createMacAction({ bridge, captureText, setDocument, setStatus, setPath }) {
    let nativeActionBusy = false;
    return async (action) => {
      if (!["capture", "clipboard", "open"].includes(action)) return;
      if (nativeActionBusy) {
        setStatus("Another reader action is in progress.");
        return;
      }
      nativeActionBusy = true;
      try {
        if (action === "capture") {
          await captureText();
          await bridge("reader-show-window");
        } else if (action === "clipboard") {
          const result = await bridge("reader-read-clipboard");
          setDocument(result);
          setStatus("Clipboard text is ready to read.");
        } else {
          const chosen = await bridge(COMMANDS.chooseFile);
          if (!chosen.path) return;
          setPath(chosen.path);
          setStatus("Opening local file…");
          const result = await bridge(COMMANDS.openFile, {
            path: chosen.path,
            mode: "offline-local"
          });
          setDocument(result);
          setStatus("Local file text is ready to read.");
        }
      } catch (error) {
        setStatus(error.message);
      } finally {
        nativeActionBusy = false;
      }
    };
  }

  function createUsabilityStudyRecorder() {
    let enabled = false;
    const events = [];
    const sessionId = `study-${Date.now().toString(36)}`;
    return {
      isEnabled: () => enabled,
      setEnabled(nextEnabled) {
        enabled = Boolean(nextEnabled);
        if (enabled) {
          events.push({ type: "study_opt_in", ts: Date.now() });
        }
      },
      record(type, meta = {}) {
        if (!enabled) return;
        const safeMeta = {};
        for (const [key, value] of Object.entries(meta)) {
          if (typeof value === "number" || typeof value === "boolean") {
            safeMeta[key] = value;
          } else if (typeof value === "string" &&
                     ["theme", "fontFamily", "direction"].includes(key)) {
            safeMeta[key] = value;
          }
        }
        events.push({ type: String(type), ts: Date.now(), meta: safeMeta });
      },
      snapshot() {
        return {
          schemaVersion: 1,
          sessionId,
          optIn: enabled,
          piiIncluded: false,
          documentTextIncluded: false,
          eventCount: events.length,
          events: events.slice()
        };
      }
    };
  }

  function initialize() {
    const byId = (id) => document.getElementById(id);
    const controls = {
      fontFamily: byId("font-family"),
      fontSize: byId("font-size"),
      fontSizeValue: byId("font-size-value"),
      letterSpacing: byId("letter-spacing"),
      wordSpacing: byId("word-spacing"),
      lineHeight: byId("line-height"),
      lineWidth: byId("line-width"),
      theme: byId("theme"),
      bionic: byId("bionic-reading"),
      ruler: byId("reading-ruler"),
      bimodal: byId("bimodal-highlighting")
    };
    const content = byId("reading-content");
    const pane = byId("reading-pane");
    const rulerOverlay = byId("ruler-overlay");
    const rulerBand = rulerOverlay.querySelector(".ruler-band");
    const rulerTop = rulerOverlay.querySelector(".ruler-shade-top");
    const rulerBottom = rulerOverlay.querySelector(".ruler-shade-bottom");
    const status = byId("status");
    const speechStatus = byId("speech-status");
    const emptyState = byId("empty-state");
    const paginationBar = byId("pagination-bar");
    const prevPageButton = byId("prev-page-button");
    const nextPageButton = byId("next-page-button");
    const pageIndicator = byId("page-indicator");
    const wordInsightBar = byId("word-insight-bar");
    const wordInsightText = byId("word-insight-text");
    const wordInsightClose = byId("word-insight-close");
    const accountStatus = byId("account-status");
    const pkceSigninButton = byId("pkce-signin-button");
    const pkceSignoutButton = byId("pkce-signout-button");
    const syncProfileButton = byId("sync-profile-button");
    const studyOptinCheckbox = byId("study-optin");
    const exportStudyButton = byId("export-study-button");
    const studyRecorder = createUsabilityStudyRecorder();
    let profile = JSON.parse(JSON.stringify(DEFAULT_PROFILE));
    let focusMode = false;
    let saveTimer = 0;
    let renderedMarkup = null;
    let reconstructedWords = [];
    let currentPageIndex = 0;
    let currentPageCount = 1;
    let activeHighlights = { sentence: null, word: null };
    let spokenText = null;
    let speechCapabilities = { wordTiming: false, sentenceTiming: false };
    const syncStatus = byId("sync-status");

    const setStatus = (message) => {
      status.textContent = message;
    };
    const updateEmptyState = () => {
      emptyState.hidden = content.textContent.trim().length > 0;
    };
    const renderContent = () => {
      const text = content.textContent;
      const markup = renderDocumentMarkup(text, reconstructedWords,
        profile.aids.bimodalHighlighting ? activeHighlights : {},
        profile.aids.bionicReading);
      if (markup !== renderedMarkup) {
        content.innerHTML = markup;
        renderedMarkup = markup;
      }
      content.setAttribute("aria-label", text || "Editable reading text");
      updateEmptyState();
    };
    const stopIfTextChanged = (text) => {
      if (spokenText !== null && spokenText !== text) {
        spokenText = null;
        bridge(COMMANDS.speechStop).catch((error) => setStatus(error.message));
      }
    };
    const updatePagination = (pageIndex, pageCount) => {
      currentPageCount = Math.max(1, Number(pageCount) || 1);
      currentPageIndex = Math.max(0, Math.min(currentPageCount - 1, Number(pageIndex) || 0));
      if (paginationBar) {
        paginationBar.hidden = currentPageCount <= 1;
        pageIndicator.textContent = `Page ${currentPageIndex + 1} of ${currentPageCount}`;
        prevPageButton.disabled = currentPageIndex <= 0;
        nextPageButton.disabled = currentPageIndex + 1 >= currentPageCount;
      }
    };
    const updateAccountUi = (session) => {
      if (!accountStatus) return;
      const signedIn = Boolean(session?.signedIn);
      accountStatus.textContent = signedIn
        ? `Signed in: ${session.displayName || session.email || "Platform account"}`
        : "Not signed in";
      pkceSignoutButton.disabled = !signedIn;
      syncProfileButton.disabled = !signedIn;
    };
    const inspectWordSyllables = async (word, extraNote = "") => {
      const cleaned = String(word || "").replace(/^[^\p{L}\p{M}]+|[^\p{L}\p{M}]+$/gu, "");
      if (!cleaned || !wordInsightBar) return;
      try {
        const res = await bridge(COMMANDS.wordSyllables, { word: cleaned });
        const suffix = extraNote ? ` (${extraNote})` : "";
        wordInsightText.textContent =
          `Syllables for "${res.word}": ${res.syllables} [${res.count}]${suffix}`;
        wordInsightBar.hidden = false;
        studyRecorder.record("word_syllables_inspected", { count: Number(res.count) || 1 });
      } catch (error) {
        setStatus(error.message);
      }
    };
    const setDocument = (nextDocument) => {
      const text = typeof nextDocument?.text === "string"
        ? nextDocument.text : "";
      stopIfTextChanged(text);
      reconstructedWords = Array.isArray(nextDocument?.reconstructedWords)
        ? nextDocument.reconstructedWords : [];
      updatePagination(nextDocument?.pageIndex ?? 0, nextDocument?.pageCount ?? 1);
      activeHighlights = { sentence: null, word: null };
      renderedMarkup = null;
      content.textContent = text;
      renderContent();
    };
    const applyProfile = (nextProfile) => {
      profile = validateProfile(nextProfile);
      document.body.dataset.theme = profile.theme;
      document.documentElement.style.setProperty("--font-family",
        `"${profile.fontFamily}", sans-serif`);
      document.documentElement.style.setProperty("--font-size",
        `${profile.fontSizePt}pt`);
      document.documentElement.style.setProperty("--letter-spacing",
        `${profile.letterSpacingEm}em`);
      document.documentElement.style.setProperty("--word-spacing",
        `${profile.wordSpacingEm}em`);
      document.documentElement.style.setProperty("--line-height",
        String(profile.lineHeight));
      document.documentElement.style.setProperty("--line-width",
        `${profile.lineWidthCh}ch`);
      controls.fontFamily.value = profile.fontFamily;
      controls.fontSize.value = String(profile.fontSizePt);
      controls.fontSizeValue.value = `${profile.fontSizePt} pt`;
      controls.letterSpacing.value = String(profile.letterSpacingEm);
      controls.wordSpacing.value = String(profile.wordSpacingEm);
      controls.lineHeight.value = String(profile.lineHeight);
      controls.lineWidth.value = String(profile.lineWidthCh);
      controls.theme.value = profile.theme;
      controls.bionic.checked = profile.aids.bionicReading;
      controls.ruler.checked = profile.aids.readingRuler;
      controls.bimodal.checked = profile.aids.bimodalHighlighting;
      rulerOverlay.classList.toggle("active", profile.aids.readingRuler);
      renderContent();
    };
    const readControls = () => ({
      schemaVersion: 1,
      fontFamily: controls.fontFamily.value,
      fontSizePt: Number(controls.fontSize.value),
      letterSpacingEm: Number(controls.letterSpacing.value),
      wordSpacingEm: Number(controls.wordSpacing.value),
      lineHeight: Number(controls.lineHeight.value),
      lineWidthCh: Number(controls.lineWidth.value),
      theme: controls.theme.value,
      aids: {
        bionicReading: controls.bionic.checked,
        readingRuler: controls.ruler.checked,
        bimodalHighlighting: controls.bimodal.checked
      }
    });
    const saveProfile = () => {
      profile = validateProfile(readControls());
      applyProfile(profile);
      window.clearTimeout(saveTimer);
      saveTimer = window.setTimeout(async () => {
        try {
          await bridge(COMMANDS.saveProfile, { profile });
          studyRecorder.record("profile_saved", {
            fontFamily: profile.fontFamily,
            fontSizePt: profile.fontSizePt,
            theme: profile.theme,
            bionicReading: profile.aids.bionicReading
          });
          setStatus("Reading profile saved on this device.");
        } catch (error) {
          setStatus(error.message);
        }
      }, 250);
    };
    const moveRuler = (event) => {
      if (!profile.aids.readingRuler) {
        return;
      }
      const paneRect = pane.getBoundingClientRect();
      const lineHeight = Math.max(24, parseFloat(
        getComputedStyle(content).lineHeight) || 32);
      setRulerY(event.clientY - paneRect.top, lineHeight);
    };
    const setRulerY = (position, lineHeight = Math.max(24, parseFloat(
      getComputedStyle(content).lineHeight) || 32)) => {
      const y = Math.max(0, Math.min(
        pane.clientHeight - lineHeight, position));
      rulerBand.style.top = `${y}px`;
      rulerBand.style.height = `${lineHeight}px`;
      rulerTop.style.height = `${y}px`;
      rulerBottom.style.top = `${y + lineHeight}px`;
    };
    const controlIds = [
      "font-family", "font-size", "letter-spacing", "word-spacing",
      "line-height", "line-width", "theme", "bionic-reading",
      "reading-ruler", "bimodal-highlighting"
    ];
    for (const id of controlIds) {
      const control = byId(id);
      control.addEventListener("input", saveProfile);
      control.addEventListener("change", saveProfile);
    }
    controls.fontSize.addEventListener("input", () => {
      controls.fontSizeValue.value = `${controls.fontSize.value} pt`;
    });
    content.addEventListener("input", () => {
      stopIfTextChanged(content.textContent);
      reconstructedWords = [];
      activeHighlights = { sentence: null, word: null };
      renderedMarkup = null;
      updateEmptyState();
    });
    content.addEventListener("blur", renderContent);
    content.addEventListener("click", (event) => {
      const chip = event.target?.closest?.(".reconstructed-word-chip");
      if (!chip) return;
      event.preventDefault();
      const showingLiteral = chip.dataset.showingLiteral === "true";
      const nextLiteral = !showingLiteral;
      chip.dataset.showingLiteral = String(nextLiteral);
      const shownText = nextLiteral ? chip.dataset.literal : chip.dataset.reconstructed;
      chip.innerHTML = profile.aids.bionicReading
        ? bionicMarkup(shownText)
        : escapeHtml(shownText);
      inspectWordSyllables(
        chip.dataset.reconstructed,
        nextLiteral
          ? `showing literal OCR: "${chip.dataset.literal}"`
          : `literal OCR: "${chip.dataset.literal}"`
      );
    });
    content.addEventListener("dblclick", () => {
      const selected = window.getSelection ? String(window.getSelection()).trim() : "";
      if (selected && !/\s/u.test(selected)) {
        inspectWordSyllables(selected);
      }
    });
    if (wordInsightClose) {
      wordInsightClose.addEventListener("click", () => {
        wordInsightBar.hidden = true;
      });
    }
    const navigatePage = async (nextIndex) => {
      try {
        const result = await bridge(COMMANDS.setPage, { pageIndex: nextIndex });
        setDocument(result);
        studyRecorder.record("page_changed", { pageIndex: nextIndex });
        setStatus(`Showing page ${(result.pageIndex ?? 0) + 1} of ${result.pageCount ?? 1}.`);
      } catch (error) {
        setStatus(error.message);
      }
    };
    if (prevPageButton && nextPageButton) {
      prevPageButton.addEventListener("click", () => navigatePage(currentPageIndex - 1));
      nextPageButton.addEventListener("click", () => navigatePage(currentPageIndex + 1));
    }
    if (pkceSigninButton) {
      pkceSigninButton.addEventListener("click", async () => {
        setStatus("Opening browser for PKCE sign-in…");
        try {
          const session = await bridge(COMMANDS.authStartPkce);
          updateAccountUi(session);
          setStatus("Signed in to Dyslexia Reader Platform.");
        } catch (error) {
          setStatus(error.message);
        }
      });
    }
    if (pkceSignoutButton) {
      pkceSignoutButton.addEventListener("click", async () => {
        try {
          const session = await bridge(COMMANDS.authSignOut);
          updateAccountUi(session);
          setStatus("Signed out from this device.");
        } catch (error) {
          setStatus(error.message);
        }
      });
    }
    if (syncProfileButton) {
      syncProfileButton.addEventListener("click", async () => {
        setStatus("Syncing reading profile with Platform…");
        try {
          const result = await bridge(COMMANDS.profileSync, { direction: "push" });
          if (result.conflict412) {
            const keepLocal = window.confirm(
              "Profile conflict (HTTP 412): a newer profile exists in the cloud.\n\nClick OK to keep your local profile and overwrite cloud, or Cancel to pull the cloud profile."
            );
            if (keepLocal) {
              await bridge(COMMANDS.profileSync, {
                direction: "push",
                forceOverwrite: true
              });
              setStatus("Kept local reading profile and updated cloud.");
            } else {
              const pulled = await bridge(COMMANDS.profileSync, { direction: "pull" });
              if (pulled.profile) {
                applyProfile(pulled.profile);
              }
              setStatus("Applied cloud reading profile to this device.");
            }
          } else {
            setStatus("Reading profile synced with Platform.");
          }
          studyRecorder.record("profile_synced", { conflict: Boolean(result.conflict412) });
        } catch (error) {
          setStatus(error.message);
        }
      });
    }
    if (studyOptinCheckbox && exportStudyButton) {
      studyOptinCheckbox.addEventListener("change", () => {
        studyRecorder.setEnabled(studyOptinCheckbox.checked);
        exportStudyButton.disabled = !studyOptinCheckbox.checked;
        setStatus(studyOptinCheckbox.checked
          ? "Anonymous local usability study mode enabled (zero PII, zero text)."
          : "Local usability study mode disabled.");
      });
      exportStudyButton.addEventListener("click", () => {
        const payload = JSON.stringify(studyRecorder.snapshot(), null, 2);
        const link = document.createElement("a");
        link.href = `data:application/json;charset=utf-8,${encodeURIComponent(payload)}`;
        link.download = `dyslexia-study-${Date.now()}.json`;
        link.click();
        setStatus("Exported anonymous local usability study JSON.");
      });
    }
    content.addEventListener("keydown", (event) => {
      if (!profile.aids.readingRuler || !event.altKey ||
          (event.key !== "ArrowUp" && event.key !== "ArrowDown")) {
        return;
      }
      const lineHeight = Math.max(24, parseFloat(
        getComputedStyle(content).lineHeight) || 32);
      const current = parseFloat(rulerBand.style.top || "0");
      setRulerY(current + (event.key === "ArrowUp" ? -lineHeight : lineHeight),
        lineHeight);
      event.preventDefault();
    });
    pane.addEventListener("pointermove", moveRuler);
    pane.addEventListener("scroll", (event) => {
      if (event.target === pane && profile.aids.readingRuler) {
        moveRuler({ clientY: pane.getBoundingClientRect().top +
          parseFloat(rulerBand.style.top || "0") });
      }
    });

    const captureText = async () => {
      setStatus("Select a screen region…");
      try {
        const result = await bridge(COMMANDS.capture);
        if (result.text) {
          setDocument(result);
          setStatus("Text captured and ready to read.");
        } else {
          setStatus("Capture was canceled or contained no readable text.");
        }
      } catch (error) {
        setStatus(error.message);
      }
    };
    byId("capture-button").addEventListener("click", captureText);
    byId("open-image-button").addEventListener("click", async () => {
      const path = byId("file-path").value.trim();
      if (!path) {
        setStatus("Choose an image file first.");
        return;
      }
      setStatus("Reading image offline…");
      try {
        const result = await bridge(COMMANDS.openFile, {
          path,
          mode: "offline-image"
        });
        setDocument(result);
        setStatus("Image text was recognized on this device.");
      } catch (error) {
        setStatus(error.message);
      }
    });
    byId("choose-file-button").addEventListener("click", async () => {
      try {
        const result = await bridge(COMMANDS.chooseFile);
        if (result.path) {
          byId("file-path").value = result.path;
          setStatus("File selected. Choose offline image reading or cloud extraction.");
        }
      } catch (error) {
        setStatus(error.message);
      }
    });
    // Native macOS menu/shortcuts call this entry point. Linux keeps its
    // existing button handlers and bridge commands.
    window.DyslexiaMacAction = createMacAction({
      bridge, captureText, setDocument, setStatus,
      setPath: (path) => { byId("file-path").value = path; }
    });
    byId("cloud-extract-button").addEventListener("click", async () => {
      const path = byId("file-path").value.trim();
      if (!path) {
        setStatus("Choose a document or handwriting image first.");
        return;
      }
      const confirmed = window.confirm(
        "Privacy notice: the selected file will be sent over HTTPS to the configured Dyslexia Reader extraction service. Continue?");
      if (!confirmed) {
        setStatus("Cloud extraction was canceled; the file was not sent.");
        return;
      }
      setStatus("Sending the confirmed file for cloud extraction…");
      try {
        const result = await bridge(COMMANDS.openFile, {
          path,
          mode: "cloud",
          confirmed: true
        });
        setDocument(result);
        setStatus("Extracted text is ready to read.");
      } catch (error) {
        setStatus(error.message);
      }
    });
    byId("save-profile-button").addEventListener("click", async () => {
      window.clearTimeout(saveTimer);
      try {
        profile = validateProfile(readControls());
        await bridge(COMMANDS.saveProfile, { profile });
        setStatus("Reading profile saved on this device.");
      } catch (error) {
        setStatus(error.message);
      }
    });
    byId("focus-button").addEventListener("click", async () => {
      focusMode = !focusMode;
      document.body.classList.toggle("focus-mode", focusMode);
      byId("focus-button").setAttribute("aria-pressed", String(focusMode));
      byId("focus-button").textContent =
        focusMode ? "Exit focus mode" : "Focus mode";
      try {
        await bridge(COMMANDS.setFocus, { enabled: focusMode });
      } catch (error) {
        focusMode = !focusMode;
        document.body.classList.toggle("focus-mode", focusMode);
        byId("focus-button").setAttribute("aria-pressed", String(focusMode));
        byId("focus-button").textContent =
          focusMode ? "Exit focus mode" : "Focus mode";
        setStatus(error.message);
      }
    });
    document.addEventListener("keydown", async (event) => {
      if (event.key === "Escape" && focusMode) {
        focusMode = false;
        document.body.classList.remove("focus-mode");
        byId("focus-button").setAttribute("aria-pressed", "false");
        byId("focus-button").textContent = "Focus mode";
        try {
          await bridge(COMMANDS.setFocus, { enabled: false });
        } catch (error) {
          focusMode = true;
          document.body.classList.add("focus-mode");
          byId("focus-button").setAttribute("aria-pressed", "true");
          byId("focus-button").textContent = "Exit focus mode";
          setStatus(error.message);
        }
      }
    });
    byId("play-button").addEventListener("click", async () => {
      const text = content.textContent;
      if (!text.trim()) {
        setStatus("Enter or capture text before starting speech.");
        return;
      }
      try {
        spokenText = text;
        await bridge(COMMANDS.speechStart, {
          text,
          voiceId: byId("voice-select").value,
          rate: Number(byId("speech-rate").value)
        });
        setStatus(byId("voice-select").value.startsWith("cloud:")
          ? "Cloud speech requested. See speech status for progress."
          : "Speech requested. See speech status for playback.");
      } catch (error) {
        setStatus(error.message);
      }
    });
    byId("pause-button").addEventListener("click", () =>
      bridge(COMMANDS.speechPause).catch((error) => setStatus(error.message)));
    byId("resume-button").addEventListener("click", () =>
      bridge(COMMANDS.speechResume).catch((error) => setStatus(error.message)));
    byId("stop-button").addEventListener("click", () =>
      bridge(COMMANDS.speechStop).catch((error) => setStatus(error.message)));
    byId("speech-rate").addEventListener("change", (event) =>
      bridge(COMMANDS.speechRate, { rate: Number(event.target.value) })
        .catch((error) => setStatus(error.message)));

    bridge(COMMANDS.state).then((state) => {
      setDocument(state);
      applyProfile(state.profile || DEFAULT_PROFILE);
      focusMode = state.mode === "focus";
      document.body.classList.toggle("focus-mode", focusMode);
      byId("focus-button").setAttribute("aria-pressed", String(focusMode));
      byId("focus-button").textContent =
        focusMode ? "Exit focus mode" : "Focus mode";
      if (state.message) {
        setStatus(state.message);
      } else {
        setStatus(state.text ? "Text is ready to read." : "Ready for text.");
      }
    }).catch((error) => setStatus(error.message));

    bridge(COMMANDS.authGetSession)
      .then((session) => updateAccountUi(session))
      .catch(() => updateAccountUi({ signedIn: false }));

    bridge(COMMANDS.voices).then((result) => {
      speechCapabilities = {
        wordTiming: Boolean(result.wordTiming),
        sentenceTiming: Boolean(result.sentenceTiming)
      };
      syncStatus.textContent = speechCapabilities.wordTiming &&
        speechCapabilities.sentenceTiming
        ? "Sentence and word timing are available for this voice."
        : "Word and sentence timing are unavailable for this voice.";
      const select = byId("voice-select");
      select.replaceChildren();
      for (const voice of result.voices) {
        const option = document.createElement("option");
        option.value = voice.id;
        option.textContent = voice.locale
          ? `${voice.displayName} (${voice.locale})`
          : voice.displayName;
        select.append(option);
      }
      if (result.voices.length === 0) {
        const option = document.createElement("option");
        option.value = "";
        option.textContent = "No system voices available";
        select.append(option);
      }
    }).catch((error) => {
      const select = byId("voice-select");
      select.replaceChildren();
      const option = document.createElement("option");
      option.value = "";
      option.textContent = "Speech unavailable";
      select.append(option);
      speechStatus.textContent = error.message;
    });

    const updateSpeechState = async () => {
      let nextUpdateDelay = 500;
      try {
        const state = await bridge(COMMANDS.speechStatus);
        const wordTiming = state.wordTiming ?? speechCapabilities.wordTiming;
        const sentenceTiming = state.sentenceTiming ?? speechCapabilities.sentenceTiming;
        const sameText = spokenText === content.textContent;
        activeHighlights = {
          sentence: sameText && sentenceTiming ? state.sentence : null,
          word: sameText && wordTiming ? state.word : null
        };
        syncStatus.textContent = wordTiming && sentenceTiming
          ? "Sentence and word timing are available."
          : sentenceTiming ? "Sentence timing is available; word timing is unavailable."
          : wordTiming ? "Word timing is available; sentence timing is unavailable."
          : "Synchronized timing is unavailable.";
        renderContent();
        const active = state.state === "playing" || state.state === "paused" || state.state === "loading";
        if (state.state === "playing") {
          nextUpdateDelay = 100;
        }
        byId("pause-button").disabled = state.state !== "playing";
        byId("resume-button").disabled = state.state !== "paused";
        byId("stop-button").disabled = !active;
        speechStatus.textContent = state.error ? `Speech: ${state.state} — ${state.error}` : `Speech: ${state.state}`;
      } catch (error) {
        speechStatus.textContent = error.message;
      }
      window.setTimeout(updateSpeechState, nextUpdateDelay);
    };
    updateSpeechState();
    updateEmptyState();
  }

  window.ReaderUiInternals = Object.freeze({
    DEFAULT_PROFILE,
    COMMANDS,
    bionicMarkup,
    clamp,
    escapeHtml,
    renderDocumentMarkup,
    validateProfile,
    createMacAction,
    createUsabilityStudyRecorder
  });

  if (typeof document !== "undefined") {
    document.addEventListener("DOMContentLoaded", initialize, { once: true });
  }
})();
