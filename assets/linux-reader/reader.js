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
    saveProfile: "reader-save-profile",
    setFocus: "reader-set-focus",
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
    let profile = JSON.parse(JSON.stringify(DEFAULT_PROFILE));
    let focusMode = false;
    let saveTimer = 0;
    let renderedText = null;
    let renderedBionic = null;

    const setStatus = (message) => {
      status.textContent = message;
    };
    const updateEmptyState = () => {
      emptyState.hidden = content.textContent.trim().length > 0;
    };
    const renderContent = () => {
      const text = content.textContent;
      if (text !== renderedText ||
          profile.aids.bionicReading !== renderedBionic) {
        content.innerHTML = profile.aids.bionicReading
          ? bionicMarkup(text)
          : escapeHtml(text);
        renderedText = text;
        renderedBionic = profile.aids.bionicReading;
      }
      content.setAttribute("aria-label", text || "Editable reading text");
      updateEmptyState();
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
    content.addEventListener("input", updateEmptyState);
    content.addEventListener("blur", renderContent);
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

    byId("capture-button").addEventListener("click", async () => {
      setStatus("Select a screen region…");
      try {
        const result = await bridge(COMMANDS.capture);
        if (result.text) {
          content.textContent = result.text;
          renderContent();
          setStatus("Text captured and ready to read.");
        } else {
          setStatus("Capture was canceled or contained no readable text.");
        }
      } catch (error) {
        setStatus(error.message);
      }
    });
    byId("open-image-button").addEventListener("click", async () => {
      const path = byId("image-path").value.trim();
      if (!path) {
        setStatus("Enter an image file path first.");
        return;
      }
      setStatus("Reading image…");
      try {
        const result = await bridge(COMMANDS.openImage, { path });
        content.textContent = result.text;
        renderContent();
        setStatus("Image text is ready to read.");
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
      const text = content.textContent.trim();
      if (!text) {
        setStatus("Enter or capture text before starting speech.");
        return;
      }
      try {
        await bridge(COMMANDS.speechStart, {
          text,
          voiceId: byId("voice-select").value,
          rate: Number(byId("speech-rate").value)
        });
        setStatus("Speech playback started; this voice provides no word timing.");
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
      if (state.text) {
        content.textContent = state.text;
      }
      applyProfile(state.profile || DEFAULT_PROFILE);
      if (state.message) {
        setStatus(state.message);
      } else {
        setStatus(state.text ? "Text is ready to read." : "Ready for text.");
      }
    }).catch((error) => setStatus(error.message));

    bridge(COMMANDS.voices).then((result) => {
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
      try {
        const state = await bridge(COMMANDS.speechStatus);
        const active = state.state === "playing" || state.state === "paused";
        byId("pause-button").disabled = state.state !== "playing";
        byId("resume-button").disabled = state.state !== "paused";
        byId("stop-button").disabled = !active;
        speechStatus.textContent = `Speech: ${state.state}`;
      } catch (error) {
        speechStatus.textContent = error.message;
      }
    };
    window.setInterval(updateSpeechState, 800);
    updateSpeechState();
    updateEmptyState();
  }

  window.ReaderUiInternals = Object.freeze({
    DEFAULT_PROFILE,
    COMMANDS,
    bionicMarkup,
    clamp,
    escapeHtml,
    validateProfile
  });

  if (typeof document !== "undefined") {
    document.addEventListener("DOMContentLoaded", initialize, { once: true });
  }
})();
