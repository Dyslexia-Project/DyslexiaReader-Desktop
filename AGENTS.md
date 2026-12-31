# DyslexiaReader-Desktop — Agent Instructions

## 1. Architecture & Companion Overview
- **This repository (`Dyslexia-Project/DyslexiaReader-Desktop`)**:
  - `include/dyslexia_reader/` & `src/common/`: Portable C++17 core, RFC 7636 S256 PKCE loopback auth (`pkce_auth.*`), OS credential stores (`credential_store.*`: macOS Keychain & Linux `libsecret-1` with `0600` fallback), ETag/`If-Match` `412` profile sync & multipart document clients (`cloud_clients.*`), and UTF-8 EN/RO syllable splitter (`syllables.*`).
  - `src/windows/` & `examples/windows_reader_demo.cpp`: Win32 + Direct2D renderer, DPAPI token persistence, Word Insights window, and Inno Setup installer (`installer/DyslexiaReader.iss`).
  - `src/mac/`: Native macOS WKWebView shell, AVFoundation cloud/local speech with automatic quota fallback, and Keychain auth.
  - `src/linux/`: Native Linux WebKitGTK shell, `libsecret-1`, Speech Dispatcher / eSpeak-NG.
  - `assets/linux-reader/`: Shared strict-CSP WebView UI used by both Linux and macOS shells.
- **Companion repository (`Dyslexia-Project/DyslexiaReader-Platform`)**:
  - Backend API, Web dashboard, and ML OCR service. When both repositories are attached to the same Antigravity Remote Project, `DyslexiaReader-Platform` is available as a sibling directory (`../DyslexiaReader-Platform`).

## 2. Build & Test Commands (Cloud / Linux Remote Agents)
- **Shared WebView UI Smoke Test:**
  ```bash
  node tests/linux_reader_ui_smoke.mjs
  ```
- **Linux & Portable C++17 Ninja Build + CTest (`-Wall -Wextra -Werror -pedantic`):**
  ```bash
  cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DDYSLEXIA_BUILD_COMMON=ON \
    -DDYSLEXIA_BUILD_LINUX_APP=ON \
    -DDYSLEXIA_ENABLE_TESSERACT=ON
  cmake --build build --parallel
  ctest --test-dir build --output-on-failure
  ```
- **Windows & macOS Verification:** Remote Agents execute on Linux; Windows (MSVC `/W4`, Direct2D, Inno Setup, Portable Zip) and macOS (`DyslexiaReader.app` bundle + CTest) are built and verified automatically by GitHub Actions `C++ Desktop CI` on every PR targeting `main`.

## 3. Mandatory Project Guardrails

### Zero Surprise Cloud / CI Costs
- Keep `.github/workflows/release.yml` triggered **only** on `v*` tag pushes and `workflow_dispatch` (never on regular branch commits or PRs).
- Keep `.github/workflows/security.yml` using the open-source MIT `gitleaks` CLI binary directly (never `gitleaks/gitleaks-action`, which requires a paid org license).
- Preserve automatic HTTP `402`/`429`/`503` cloud-to-local TTS fallback (`QuotaExceededFallback`) so users never hit silent failures or runaway cloud retries.

### Zero Security Threats (Public Repository)
- **Never commit secrets or certificates:** Do not commit `.env`, API tokens, or `.pfx`/`.p12` signing certificates. Store runtime secrets only in Antigravity **Project Settings > Environment** or GitHub Actions Secrets.
- **Preserve WebView & Credential Security:** Keep the strict WebView CSP (`default-src 'none'; script-src 'self'; ...`) in `assets/linux-reader/index.html`, OS-backed credential stores (DPAPI / Keychain / `libsecret-1` with `0600` fallback), and opt-in-only (default OFF, zero-PII, zero-document-text) local Usability Study Mode.

### Git & Pull Request Workflow
- `main` is protected by `Protect Main Branch`. Make changes on feature/fix/chore branches, open a PR targeting `main`, verify `C++ Desktop CI` (all 4 jobs) and `Security Scan (CodeQL & Gitleaks)` (all 3 jobs) pass, and then merge.
