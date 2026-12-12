# Dyslexia Reader — Desktop

A free, native desktop reading assistant that turns text captured from the screen into a customizable reading window, with local OCR and cloud text-to-speech.

**Repository:** [DyslexiaApp](https://github.com/Dyslexia-Project/DyslexiaApp). The dashboard and backend are maintained in [DyslexiaPlatform](https://github.com/Dyslexia-Project/DyslexiaPlatform).

**Status:** the C++ reader includes bundled fonts, live typography and theme controls, visual reading aids, and cloud speech playback with word and sentence highlighting. An experimental Linux capture/speech adapter and offline WebKitGTK reader shell are also available; the native Linux window target requires WebKitGTK 4.1 development files.

## Building the Windows prototype

Use Visual Studio's C++ desktop workload with a Windows 10 SDK, then run from
PowerShell or a Developer Command Prompt:

```powershell
cmake -S . -B build -A x64
cmake --build build --config Debug
.\build\Debug\dyslexia_reader_demo.exe
```

The in-memory font loader uses `IDWriteFactory5` and requires Windows 10 build
15063 or later. The demo displays deterministic mock OCR content; it does not
perform screen capture or OCR.

The reader toolbar supports font family, font size, letter spacing, line height,
Bionic emphasis, the interactive Reading Ruler, semantic color themes, cloud
voice selection, bimodal highlighting, Play/Pause, Stop, and speech speed.

## Cloud speech setup

Start the Dyslexia Platform backend with `GOOGLE_CLOUD_API_KEY` set in the backend environment. The desktop uses `http://localhost:8080` by default. Set `DYSLEXIA_PLATFORM_URL` before launching it to point at another backend. Remote endpoints use HTTPS.

Choose **Bilingual Auto (Cloud)** to switch between Romanian and English, or choose either cloud voice to override detection. The reader sends the passage requested for playback to the backend and uses the returned audio and timestamps. Selecting a word uses the surrounding sentence to identify the language while sending only that word. Speech needs the configured backend and Google Cloud access. Windows voice packs are optional for the application.

Windows remains the original first target. The macOS hybrid reader is available as a development bundle; see the platform-specific instructions below.

## macOS desktop reader (development bundle)

The macOS reader reuses the C++ OCR, paragraph reconstruction, JSON profile
store and shared local HTML/CSS/JavaScript UI. The UI runs in native WKWebView
through WebView 0.12.0. AppKit supplies the menu bar, file chooser and clipboard;
AVFoundation supplies installed local voices and cloud audio playback.

Install Xcode or the command-line tools (`xcode-select --install` if needed)
and Homebrew for your architecture. On Apple Silicon use native arm64 Terminal
and Homebrew (usually `/opt/homebrew`); on Intel use x86_64 Homebrew (usually
`/usr/local`). Do not mix arm64 and x86_64 libraries in one build. From the
repository root:

```sh
brew install cmake pkgconf tesseract leptonica nlohmann-json
# Confirm the current shell and Homebrew match the intended architecture.
uname -m
brew --prefix
# arm64 on Apple Silicon; x86_64 on an Intel Mac (native shell).
ARCH=$(uname -m)
PREFIX=$(brew --prefix)
cmake -S . -B "cmake-build-mac-$ARCH" \
  -DCMAKE_OSX_ARCHITECTURES="$ARCH" \
  -DCMAKE_PREFIX_PATH="$PREFIX" \
  -DDYSLEXIA_BUILD_MAC_APP=ON -DDYSLEXIA_ENABLE_TESSERACT=ON \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build "cmake-build-mac-$ARCH" --parallel
ctest --test-dir "cmake-build-mac-$ARCH" --output-on-failure
open "cmake-build-mac-$ARCH/DyslexiaReader.app"
```

The initial configure fetches the pinned WebView dependency and English/Romanian
OCR models. The app bundle packages the UI, fonts and tessdata; it is a local
development build linked against installed Homebrew libraries, not a signed,
notarized or standalone installer. For a different architecture, configure a
fresh build directory with matching dependencies. Intel compilation and runtime
must be verified on a suitable x86_64 environment before claiming support.

Use the **DR** menu bar item or the reader controls:

| Action | Shortcut / behavior |
| --- | --- |
| Capture Text | `Cmd+Shift+R`: select a screen region; native capture pixels are retained for OCR and paragraph reconstruction. |
| Paste Clipboard Text | `Cmd+Shift+V`: import copied plain text locally, with no OCR or upload. |
| Open File | `Cmd+O` in the active reader: choose a UTF-8 `.txt` file (up to 1 MiB) or an image for local OCR (PNG, JPEG, TIFF, BMP, WebP). |
| Show / Hide Reader | Use the DR menu; hide rather than quit to keep shortcuts available. |
| Quit | Use the DR menu or `Cmd+Q`. |

Capture and clipboard shortcuts are registered system-wide while the reader is
running (using the Carbon hotkey API). If another app or system shortcut owns a
combination, the menu shows an in-app fallback. `Cmd+O` remains app-local so it
does not take the Open shortcut from other apps. On the first screen capture,
grant the requested Screen Recording permission in System Settings → Privacy &
Security and relaunch the reader if macOS asks. Rebuilt unsigned/ad-hoc development
bundles may need permission again. Capture cancellation must not replace the
current document. Test Retina and external displays at their native resolutions.

The local reading profile is stored at
`~/Library/Application Support/DyslexiaReader/reading-profile.json`. Change the
font, spacing or theme and click Save profile; quit and reopen to verify the
schema-v1 profile is restored. The profile does not contain captured text or
cloud credentials. The local speech provider uses installed macOS voices; a
voice may need to be downloaded from macOS settings before offline use.

Cloud TTS is optional and requires a running Dyslexia Platform backend with
its provider configured. Launch the executable from a terminal to supply its
environment (quit an existing reader first):

```sh
export DYSLEXIA_PLATFORM_API_BASE_URL=http://localhost:8080
# Set DYSLEXIA_PLATFORM_API_TOKEN only if the backend requires it.
"./cmake-build-mac-$ARCH/DyslexiaReader.app/Contents/MacOS/DyslexiaReader"
```

Use HTTPS for remote servers. Select a Cloud voice and explicitly confirm
before transmitting the passage. Local capture, OCR and installed local voices
remain available without a backend. The current macOS shell supports cloud
speech passages up to 2,500 UTF-16 units. Cloud document extraction and native
focus mode are not implemented in this shell.

Manual release checks: capture English and Romanian text at normal and Retina
scaling, cancel a capture, open an image and a UTF-8 text file, paste clipboard
text and handle an empty clipboard, invoke shortcuts with the reader hidden,
restore the saved profile, and verify offline speech (including pause/resume,
stop, speed and word highlighting). Test cloud speech and error handling
against the configured backend separately. Run the shared UI smoke test with
`node tests/linux_reader_ui_smoke.mjs` if Node.js is installed.

## Linux desktop prototype

The experimental Linux shell uses the pinned `webview` 0.12.0 C++ API with
GTK 3 and WebKitGTK 4.1. The UI is loaded from local files, uses a restrictive
Content Security Policy, and sends native commands through the validated
`BridgeRouter`; it does not connect to a remote web service. Fonts are copied
from the bundled assets beside the executable.

Install the build and runtime dependencies for your distribution:

```sh
# Arch Linux
sudo pacman -S --needed base-devel cmake pkgconf curl gtk3 webkit2gtk-4.1 \
  tesseract leptonica libspeechd speech-dispatcher espeak-ng grim slurp \
  nlohmann-json

# Ubuntu 24.04 or newer
sudo apt install build-essential cmake pkg-config libcurl4-openssl-dev \
  nlohmann-json3-dev libglib2.0-dev libgtk-3-dev libwebkit2gtk-4.1-dev \
  tesseract-ocr libtesseract-dev libleptonica-dev libspeechd-dev \
  speech-dispatcher libespeak-ng-dev espeak-ng grim slurp

# Fedora
sudo dnf install gcc-c++ cmake pkgconf-pkg-config libcurl-devel \
  nlohmann-json-devel glib2-devel gtk3-devel webkit2gtk4.1-devel \
  tesseract-devel leptonica-devel speech-dispatcher-devel espeak-ng-devel \
  espeak-ng grim slurp
```

Configure, build, and run tests:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DDYSLEXIA_BUILD_LINUX_APP=ON -DDYSLEXIA_ENABLE_TESSERACT=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/dyslexia_reader_app
```

The reader accepts `--capture` to capture a selection at startup, or
`--file IMAGE_PATH` to OCR an existing image before opening the window. On
Wayland, capture tries `grim` and `slurp`, then Spectacle, GNOME Screenshot,
and the XDG Desktop Portal. On X11 it tries `maim -s`, Spectacle, GNOME
Screenshot, and the portal. The optional fallback commands are only needed if
the preferred tools are unavailable. Capture processes are started directly
without a shell, and temporary image files are private and removed after
decoding.

Offline speech prefers Speech Dispatcher and automatically falls back to
eSpeak NG when its daemon or adapter is unavailable. The eSpeak NG adapter
supports English and Romanian voices and reports timing only when it receives
real engine events. Speech Dispatcher does not report word or sentence timing,
so synchronized highlighting is disabled for that backend. eSpeak pause
cancels the current utterance and resumes at its latest word boundary rather
than preserving a partial word.

Use the file chooser for offline image OCR or for an explicitly confirmed
cloud extraction request. PDFs, DOCX files, plain text, and handwriting images
are sent only after the upload confirmation, and require
`DYSLEXIA_PLATFORM_API_BASE_URL`; an optional bearer token can be supplied
through `DYSLEXIA_PLATFORM_API_TOKEN`. Reading profiles and separate app
settings are saved under
`$XDG_CONFIG_HOME/dyslexia-reader/` or `$HOME/.config/dyslexia-reader/`.

If WebKitGTK opens a blank window under Wayland, try:

```sh
WEBKIT_DISABLE_DMABUF_RENDERER=1 ./build/dyslexia_reader_app
```

If WebKitGTK 4.1 or GTK 3 development files are missing, CMake warns and skips
the `dyslexia_reader_app` target while keeping the portable common layer
buildable. Set `-DDYSLEXIA_BUILD_LINUX_APP=OFF` to skip the Linux adapters and
shell; combine it with `-DDYSLEXIA_ENABLE_TESSERACT=OFF` to build without OCR
dependencies. When the application target is enabled and system dependencies
are present, CMake fetches the pinned WebView source into the build directory.
The first Tesseract-enabled configure may also download the `eng` and `ron`
language models; OCR and reading at runtime are local.

## Free and independent

Screen capture, local OCR, reading customization, and local settings are available without a platform connection.

The platform provides settings synchronization, account management, and cloud services. A platform outage, expired subscription, or sign-out must leave local functionality available.

Free pricing and open-source licensing are separate decisions. The source license is still to be selected.

## Reading workflow

1. Run the app in the Windows system tray.
2. Press a configurable global keyboard shortcut.
3. Select a rectangular area of the screen.
4. Extract text locally using OCR.
5. Open the text in a movable, resizable reading window above the current application.
6. Adjust its appearance or listen using a local or explicitly selected cloud voice.
7. Close the reader and return focus to the original application.

The reader defaults to a non-modal floating window. A focus reading mode provides a full-screen reading surface for longer passages or captured book pages. Both modes display a reformatted copy of captured text; they do not change another application's fonts or document.

## Reading modes

- **Floating:** a movable, resizable reader above the current application, with other applications available for interaction.
- **Focus (blocking):** a full-screen reader on the selected display that covers the background and prevents clicks from passing through to applications underneath. Provide scrolling, reading customization, and speech controls for sustained reading.

Switch modes from the tray menu or reader controls, and choose the default in local settings. Keep a visible exit control and an Escape shortcut to leave focus mode and restore the previous reader position. Normal system shortcuts remain available; focus mode does not lock the desktop or prevent switching applications.

Book reading initially uses captured text. Importing complete books and automatic page turning are outside the first MVP.

## Reader toolbar

Both reading modes include a toolbar inside the reader, so text appearance and speech can be controlled without opening the main settings window.

Keep Play/Pause, Stop, speech speed, text size, and the appearance-panel button visible. Place detailed typography and color controls in an expandable panel to preserve reading space. Keep controls outside the text area, with labels, keyboard access, and visible focus.

| Tool group | Controls |
| --- | --- |
| Text appearance | Font family, size, weight, letter spacing, word spacing, line spacing, and line width. |
| Colors | Text and background colors, contrast presets, and reset to the active profile. |
| Speech playback | Play/Pause, Stop, speed, volume, voice selection, and a clear local/cloud provider label. |
| Reading selection | Read all text or a selected passage; copy selected text. |
| Profiles | Choose a saved reading profile or save the current appearance and voice preferences. |
| Window | Switch floating/focus mode and close or exit focus mode. |

Appearance changes update the existing text immediately without repeating capture or OCR, and must not restart speech. Session adjustments remain temporary until saved to a reading profile; saving follows the profile synchronization setting.

Speech starts when the user presses Play. If text is selected, play that selection; otherwise read the full passage. Show loading, playing, paused, and error states clearly, and allow Stop to cancel pending generation as well as playback. If the selected provider cannot resume paused playback, explain the behavior instead of silently restarting the passage.

Keep local voices available when disconnected. Selecting a cloud voice must make the text-sharing behavior clear before playback. Later reading aids can include sentence navigation and synchronized highlighting where the speech provider exposes usable timing information.

## Planned features

| Area | Behavior |
| --- | --- |
| Tray | Capture, show reader, switch floating/focus mode, pause/stop speech, settings, account status when connected, quit. |
| Capture | Configurable shortcut, selection cancellation, multiple monitors, mixed display scaling. |
| Local OCR | On-device text recognition, language selection, clear handling of missing language packs or unreadable captures. |
| Reader | Font family and size, letter/word/line spacing, text and background colors, line width, reusable reading profiles. |
| Reader toolbar | Live text appearance controls, voice selection, Play/Pause, Stop, speed, volume, and profile controls in both modes. |
| Focus reading | Full-screen blocking surface on the selected display, scrolling, speech controls, visible exit, Escape to leave. |
| Local speech | Available Windows voices, voice selection, speed, playback controls. |
| Accessibility | Keyboard operation, visible focus, accessible controls, high-contrast support. |
| Cloud integration | Account connection, reading-profile sync, subscription voices through the platform API. |

Reading preferences vary between people. Provide adjustable profiles and validate them with users who have dyslexia rather than assuming one font or color scheme suits everyone.

## Technology direction

Keep the desktop runtime and underlying engine in C++. Use native Windows integrations for the tray, hotkeys, capture, and reading window. The browser dashboard lives in the separate platform repository.

| Component | Proposed approach |
| --- | --- |
| Desktop shell and local settings | C++ with Win32 windows and controls. |
| Text layout and rendering | DirectWrite with Direct2D. |
| Tray and shortcut | Windows notification-area and global-hotkey APIs. |
| Capture | Native capture adapter; prototype and measure the capture path before selecting the final API. |
| OCR | Windows OCR through C++/WinRT for the first prototype. |
| Local speech | Windows speech synthesis through a provider adapter. |
| Preferences | Versioned local configuration; no hosted database required. |
| Platform connection | HTTPS/JSON client behind a separate integration interface. |

Windows exposes [tray icons](https://learn.microsoft.com/en-us/windows/win32/shell/notification-area), [global hotkeys](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-registerhotkey), and [DirectWrite text layout](https://learn.microsoft.com/en-us/windows/win32/directwrite/direct-write-portal) to native desktop applications.

The proposed Windows OCR and WinRT speech APIs require package identity according to Microsoft's [desktop API support documentation](https://learn.microsoft.com/en-us/windows/apps/desktop/modernize/winrt-api-desktop-app-support). Validate MSIX deployment early. OCR also requires [available language packs](https://learn.microsoft.com/en-us/uwp/api/windows.media.ocr.ocrengine.availablerecognizerlanguages). Detect missing resources and explain how to install them; installed resources must work offline.

The macOS development shell reuses portable engine logic with platform-specific capture, speech and window integration. Distribution and credential integration remain separate work.

## Engine boundaries and versions

Keep the engine separate from the tray UI within this repository. It should expose capture-processing orchestration, OCR and speech provider interfaces, and reading-profile logic without depending on the web platform.

The initial portable interfaces, domain contracts, mock providers, and implementation sequence are documented in [the desktop engine architecture](docs/architecture/desktop-engine-architecture.md).
The bundled font assets and their redistribution notices are listed in [third-party font notices](docs/third-party-fonts.md).

Start with one bundled engine and display separate versions in Settings → About and diagnostic reports:

```text
Desktop app:       0.1.0
Reading engine:    0.1.0
Platform API:      v1 (when connected)
```

These are illustrative versions, not existing releases. App and engine versions may advance independently. Track the upstream OCR/speech provider identity separately; an OS-provided engine is updated by the OS rather than by this app.

The MVP bundles a tested app/engine combination. Engine downloads, version selection, and rollback are later features. Independent version labels do not require a runtime manager, network service, or third repository.

## Local settings and synchronization

All reading and device settings must be editable inside the app without signing in.

Reading profiles can synchronize through the platform when enabled. Shortcuts, startup behavior, default reading mode, window placement, installed voices, and device-specific OCR resources remain local. If a synced profile references an unavailable font or voice, use a local fallback and explain the substitution.

Apply local changes immediately and queue eligible changes while offline. Use a versioned settings format and server revision checks so concurrent edits can be detected and resolved. A sync error must never block capture or reading.

## Data handling

- Process screenshots and OCR locally by default; keep captures transient unless the user explicitly saves them.
- Do not upload captured text merely because an account is connected or settings sync is enabled.
- Cloud speech sends the selected text to the chosen service only when the user enables or requests it; explain that behavior at selection time.
- Keep account tokens in OS-protected credential storage and provider secrets on the platform server.
- Keep captured text, screenshots, and tokens out of diagnostic logs.

## Compatibility and performance

The product goal is quick access and broad compatibility across ordinary desktop applications. Treat the competitive advantage as a hypothesis to validate through user trials and comparison measurements.

An [always-on-top window](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setwindowpos) can stay above ordinary windows, but that does not guarantee visibility over every desktop surface. Secure desktops, capture-protected content, exclusive fullscreen applications, and competing topmost windows require explicit limits and testing. Windows capture APIs also impose [protected-content and desktop-access restrictions](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/desktop-dup-api).

Measure shortcut-to-selector time, selection-to-readable-text time, time to first speech, idle CPU, memory, and OCR accuracy on documented reference hardware. Keep OCR and network requests off the UI thread. Cloud calls must never delay the local reading path.

## Delivery plan

1. **Technical prototype:** shortcut → snip → local OCR → reader; verify installation, fonts, display scaling, and window behavior.
2. **Free desktop MVP:** tray, floating and focus reading modes, reader toolbar, persistent settings, reading profiles, local speech, keyboard accessibility, offline operation.
3. **Platform integration:** browser sign-in, profile sync, cloud voice access, graceful disconnection.
4. **Later:** additional providers, engine switching, macOS, and more advanced reading assistance based on user feedback.

Release gates include operation with networking disabled, no account, and an unavailable platform; mixed-DPI monitor checks; accessible reader controls; focus-mode exit and focus restoration; and a documented compatibility matrix.

## Repository boundary

`DyslexiaApp` owns the tray app, C++ engine, native adapters, installer, desktop tests, and desktop releases.

`DyslexiaPlatform` owns the React dashboard, Java Spring Boot backend, account services, PostgreSQL schema, API contracts, subscriptions, and cloud integrations. Shared contracts are versioned and consumed by both repositories; neither repository imports the other's private implementation.

Build and installation instructions will be added when an executable prototype exists.
