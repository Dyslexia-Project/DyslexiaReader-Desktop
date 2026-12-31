#include "dyslexia_reader/caching_cloud_speech_client.hpp"
#include "dyslexia_reader/paragraph_rebuilder.hpp"
#include "dyslexia_reader/tesseract_ocr_engine.hpp"
#include "dyslexia_reader/windows/direct2d_text_renderer.hpp"
#include "dyslexia_reader/windows/document_import_client.hpp"
#include "dyslexia_reader/windows/font_resource_loader.hpp"
#include "dyslexia_reader/windows/pkce_auth_client.hpp"
#include "dyslexia_reader/windows/platform_profile_client.hpp"
#include "dyslexia_reader/windows/profile_store.hpp"
#include "dyslexia_reader/windows/screen_capturer.hpp"
#include "dyslexia_reader/windows/speech_synthesizer.hpp"
#include "dyslexia_reader/windows/cloud_speech_client.hpp"
#include "dyslexia_reader/windows/tray_shell.hpp"
#include "dyslexia_reader/windows/word_insights.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <winrt/base.h>

#if defined(_MSC_VER)
#pragma comment(                                                               \
    linker,                                                                    \
    "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif

#include <atomic>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace {

using namespace dyslexia_reader;
using namespace dyslexia_reader::windows;

constexpr wchar_t kCoordinatorClassName[] = L"DyslexiaReader.CoordinatorWindow";
constexpr UINT kMsgStartCapture = WM_APP + 0x51;
constexpr UINT kMsgOcrCompleted = WM_APP + 0x52;
constexpr UINT kMsgPlatformCompleted = WM_APP + 0x53;
constexpr UINT kMsgStartHandwritingSnip = WM_APP + 0x54;

std::wstring wide_from_utf8_lossy(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (size <= 0) {
        return L"Operation failed.";
    }
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                        wide.data(), size);
    return wide;
}

const char* ocr_tag_for_language(ReaderLanguage language) {
    switch (language) {
    case ReaderLanguage::Romanian:
        return "ro-RO";
    case ReaderLanguage::BilingualEnRo:
        return "en+ro";
    case ReaderLanguage::English:
    default:
        return "en-US";
    }
}

ReadingDocument build_welcome_document(
    ReaderLanguage language = ReaderLanguage::English) {
    if (language == ReaderLanguage::BilingualEnRo) {
        return build_reading_document_from_utf16(
            u"Bilingual Mode (English & Rom\u00E2n\u0103) — Smart OCR & Speech.\n\n"
            u"This mode recognizes mixed English & Romanian text, diacritics (\u0103, \u00E2, \u00EE, \u0219, \u021B), "
            u"and symbols like &, %, @, and \u20AC.\n\n"
            u"Cititorul comut\u0103 automat vocile cloud \u00EEntre englez\u0103 \u0219i rom\u00E2n\u0103. "
            u"Pentru redare, textul selectat este trimis serviciului de sintez\u0103 vocal\u0103.\n\n"
            u"Try pressing Play (Space) now, or capture any bilingual PDF & web page with Ctrl+Shift+R.");
    }
    if (language == ReaderLanguage::Romanian) {
        return build_reading_document_from_utf16(
            u"Bun venit \u00EEn Dyslexia Reader Desktop (Rom\u00E2n\u0103 & Englez\u0103).\n\n"
            u"Ac\u021Biuni Rapide & Accesibilitate Ferestre (HCI):\n"
            u"Ap\u0103sa\u021Bi Snip sau scurt\u0103tura global\u0103 Ctrl+Shift+R oriunde \u00Een "
            u"Windows pentru a decupa text de pe ecran cu OCR offline \u00Een limba rom\u00E2n\u0103 "
            u"(cu suport complet pentru diacritice: \u0103, \u00E2, \u00EE, \u0219, \u021B) \u0219i simboluri (&, %, \u20AC).\n\n"
            u"Ap\u0103sa\u021Bi Paste (Ctrl+Shift+V) pentru a \u00Eenc\u0103rca instantaneu text din "
            u"Clipboard. C\u00E2nd fereastra principal\u0103 este ascuns\u0103 sau minimizat\u0103, "
            u"aplica\u021Bia din fundal revine automat la dimensiunea original\u0103, iar pastila "
            u"Quick-Access r\u0103m\u00E2ne pe marginea ecranului (Legea lui Fitts).\n\n"
            u"Cele 3 Paradigme Ergonomice de Fereastr\u0103 (Alt+1 / Alt+2 / Alt+3):\n"
            u"Comuta\u021Bi instantaneu \u00Eentre Fereastra Studio Calm\u0103 (Alt+1), Cardul Flotant In-Situ "
            u"ancorat l\u00E2ng\u0103 zona scanat\u0103 (Alt+2) \u0219i Sidecar Dock 60/40 Split-Screen "
            u"(Alt+3), unde aplica\u021Bia dvs. ocup\u0103 60% \u00Een st\u00E2nga \u0219i cititorul 40% \u00Een dreapta.\n\n"
            u"Control Direct, Zoom & Dic\u021Bionar pe Tab-uri:\n"
            u"Folosi\u021Bi Ctrl + Roti\u021Ba Mouse-ului (sau Ctrl + +/-) pentru m\u0103rire live, "
            u"butonul Panou + (Ctrl+Shift+T) pentru cursoare avansate, F1 pentru lista scurt\u0103turilor "
            u"\u0219i Click-Dreapta (sau tasta D) pe orice cuv\u00E2nt pentru dic\u021Bionar.");
    }
    return build_reading_document_from_utf16(
        u"Welcome to Dyslexia Reader Desktop (English & Rom\u00E2n\u0103).\n\n"
        u"Quick Actions & Calm Window Accessibility (HCI):\n"
        u"Click Snip or press Ctrl+Shift+R anywhere on Windows to select text "
        u"from your screen with offline English, Romanian, or Bilingual (EN+RO) "
        u"OCR — including diacritics & symbols (&, %, \u20AC).\n\n"
        u"Click Paste (Ctrl+Shift+V) to load clipboard text. When you minimize "
        u"or hide this window (Ctrl+Shift+D), your background app automatically "
        u"returns to its original size and the screen-edge Quick-Access Pill "
        u"stays one click away (Fitts's Law).\n\n"
        u"3 Ergonomic Window Paradigms (Alt+1 / Alt+2 / Alt+3):\n"
        u"Switch instantly between Calm Standalone Studio (Alt+1), Context-Anchored "
        u"In-Situ Snippet (Alt+2), and 60/40 Split-Screen Sidecar Dock (Alt+3), "
        u"giving 60% to your PDF or browser and 40% to Dyslexia Reader.\n\n"
        u"Direct Zoom, Grouped Controls & Tabbed Dictionary:\n"
        u"Hold Ctrl + MouseWheel (or Ctrl + +/-) to zoom live, use Text / Aids / "
        u"Audio / Tools menus (or click Sliders for full controls), press F1 for "
        u"shortcuts, and Right-Click or press D on any word for definitions.");
}

class QuickAccessPillWindow final {
public:
    struct Callbacks {
        std::function<void()> onCapture;
        std::function<void()> onPaste;
        std::function<void()> onOpenReader;
        std::function<void()> onOpenSidecar;
        std::function<void()> onDismissPill;
    };

    QuickAccessPillWindow() = default;
    ~QuickAccessPillWindow() { destroy(); }

    QuickAccessPillWindow(const QuickAccessPillWindow&) = delete;
    QuickAccessPillWindow& operator=(const QuickAccessPillWindow&) = delete;

    bool create(HINSTANCE instance, Callbacks callbacks) {
        if (hwnd_ != nullptr) {
            return true;
        }
        instance_ = instance != nullptr ? instance : GetModuleHandleW(nullptr);
        callbacks_ = std::move(callbacks);

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &QuickAccessPillWindow::wnd_proc;
        wc.hInstance = instance_;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kPillClassName;
        if (RegisterClassExW(&wc) == 0 &&
            GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }

        RECT work{0, 0, 1280, 800};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const UINT dpi = GetDpiForSystem() == 0 ? 96U : GetDpiForSystem();
        const int w = MulDiv(62, static_cast<int>(dpi), 96);
        const int h = MulDiv(194, static_cast<int>(dpi), 96);
        const int x = work.right - w;
        const int y = work.top + std::max<int>(40, (work.bottom - work.top - h) / 3);

        hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kPillClassName, L"Dyslexia Quick Pill",
            WS_POPUP | WS_CLIPCHILDREN, x, y, w, h,
            nullptr, nullptr, instance_, this);
        if (hwnd_ == nullptr) {
            return false;
        }
        try_round_corners(hwnd_);
        create_buttons(dpi);
        update_theme(theme_, language_);
        return true;
    }

    void destroy() noexcept {
        if (hwnd_ != nullptr && IsWindow(hwnd_)) {
            DestroyWindow(hwnd_);
        }
        hwnd_ = nullptr;
        if (font_ != nullptr) {
            DeleteObject(font_);
            font_ = nullptr;
        }
        if (bgBrush_ != nullptr) {
            DeleteObject(bgBrush_);
            bgBrush_ = nullptr;
        }
    }

    void set_visible(bool visible) {
        if (hwnd_ == nullptr || !IsWindow(hwnd_)) {
            return;
        }
        if (visible) {
            snap_to_monitor_edge();
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
            InvalidateRect(hwnd_, nullptr, TRUE);
        } else {
            ShowWindow(hwnd_, SW_HIDE);
        }
    }

    void update_theme(ThemeId theme, ReaderLanguage lang) {
        theme_ = theme;
        language_ = lang;
        if (bgBrush_ != nullptr) {
            DeleteObject(bgBrush_);
            bgBrush_ = nullptr;
        }
        bgBrush_ = CreateSolidBrush(surface_color());
        const bool isRo = (language_ == ReaderLanguage::Romanian);
        if (btnSnip_ != nullptr) SetWindowTextW(btnSnip_, L"Snip");
        if (btnPaste_ != nullptr) SetWindowTextW(btnPaste_, isRo ? L"Lipire" : L"Paste");
        if (btnOpen_ != nullptr) SetWindowTextW(btnOpen_, isRo ? L"Cititor" : L"Reader");
        if (btnDock_ != nullptr) SetWindowTextW(btnDock_, L"Dock");
        if (hwnd_ != nullptr && IsWindow(hwnd_)) {
            InvalidateRect(hwnd_, nullptr, TRUE);
        }
    }

private:
    static constexpr wchar_t kPillClassName[] = L"DyslexiaReader.QuickEdgePill";
    static constexpr int kBtnSnip = 5101;
    static constexpr int kBtnPaste = 5102;
    static constexpr int kBtnOpen = 5103;
    static constexpr int kBtnDock = 5104;
    static constexpr int kBtnHide = 5105;

    COLORREF surface_color() const noexcept {
        switch (theme_) {
        case ThemeId::Sepia:
            return RGB(235, 224, 200);
        case ThemeId::DarkHighContrast:
            return RGB(24, 28, 36);
        case ThemeId::WarmCream:
        default:
            return RGB(246, 240, 226);
        }
    }

    COLORREF accent_color() const noexcept {
        return theme_ == ThemeId::DarkHighContrast ? RGB(96, 165, 250)
                                                   : RGB(37, 99, 235);
    }

    COLORREF text_color() const noexcept {
        return theme_ == ThemeId::DarkHighContrast ? RGB(248, 250, 252)
                                                   : RGB(20, 20, 20);
    }

    static void try_round_corners(HWND hwnd) {
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        if (dwm == nullptr) return;
        using Fn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
        auto fn = reinterpret_cast<Fn>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
        if (fn != nullptr) {
            constexpr DWORD kCornerPref = 33;
            const DWORD roundPref = 2U;
            fn(hwnd, kCornerPref, &roundPref, sizeof(roundPref));
        }
    }

    void create_buttons(UINT dpi) {
        font_ = CreateFontW(-MulDiv(11, static_cast<int>(dpi), 96), 0, 0, 0,
                            FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                            L"Segoe UI");
        const auto mk = [this](const wchar_t* txt, int id, int xDip, int yDip,
                               int wDip, int hDip, UINT d) {
            HWND b = CreateWindowExW(
                0, L"BUTTON", txt, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                MulDiv(xDip, static_cast<int>(d), 96),
                MulDiv(yDip, static_cast<int>(d), 96),
                MulDiv(wDip, static_cast<int>(d), 96),
                MulDiv(hDip, static_cast<int>(d), 96),
                hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                instance_, nullptr);
            if (b != nullptr && font_ != nullptr) {
                SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(font_), FALSE);
            }
            return b;
        };
        btnHide_ = mk(L"\x00D7", kBtnHide, 38, 4, 18, 18, dpi);
        btnSnip_ = mk(L"Snip", kBtnSnip, 6, 26, 50, 36, dpi);
        btnPaste_ = mk(L"Paste", kBtnPaste, 6, 66, 50, 36, dpi);
        btnOpen_ = mk(L"Reader", kBtnOpen, 6, 106, 50, 36, dpi);
        btnDock_ = mk(L"Dock", kBtnDock, 6, 146, 50, 36, dpi);
    }

    void snap_to_monitor_edge() {
        if (hwnd_ == nullptr) return;
        RECT rc{};
        if (!GetWindowRect(hwnd_, &rc)) return;
        HMONITOR mon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (mon == nullptr || !GetMonitorInfoW(mon, &mi)) return;
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        const int midX = (rc.left + rc.right) / 2;
        const int monMidX = (mi.rcWork.left + mi.rcWork.right) / 2;
        const int snappedX = (midX < monMidX) ? mi.rcWork.left : (mi.rcWork.right - w);
        const int clampedY = std::clamp<long>(
            rc.top, mi.rcWork.top + 12,
            std::max<long>(mi.rcWork.top + 12, mi.rcWork.bottom - h - 12));
        SetWindowPos(hwnd_, HWND_TOPMOST, snappedX, clampedY, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE);
    }

    void draw_pill_button(const DRAWITEMSTRUCT* dis) const {
        if (dis == nullptr || dis->hDC == nullptr) return;
        HDC hdc = dis->hDC;
        RECT rc = dis->rcItem;
        HBRUSH bg = CreateSolidBrush(surface_color());
        if (bg != nullptr) {
            FillRect(hdc, &rc, bg);
            DeleteObject(bg);
        }
        const bool isPrimary = (dis->CtlID == kBtnSnip);
        const bool pressed = (dis->itemState & ODS_SELECTED) != 0;
        const COLORREF fill = isPrimary
                                  ? accent_color()
                                  : (theme_ == ThemeId::DarkHighContrast
                                         ? RGB(38, 44, 58)
                                         : RGB(255, 255, 255));
        const COLORREF fg = isPrimary ? RGB(255, 255, 255) : text_color();
        const COLORREF border = isPrimary ? accent_color() : RGB(160, 155, 145);
        HBRUSH bFill = CreateSolidBrush(fill);
        HPEN pen = CreatePen(PS_SOLID, 1, border);
        HGDIOBJ oldB = bFill != nullptr ? SelectObject(hdc, bFill) : nullptr;
        HGDIOBJ oldP = pen != nullptr ? SelectObject(hdc, pen) : nullptr;
        RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 8, 8);
        if (oldP != nullptr) SelectObject(hdc, oldP);
        if (oldB != nullptr) SelectObject(hdc, oldB);
        if (pen != nullptr) DeleteObject(pen);
        if (bFill != nullptr) DeleteObject(bFill);

        wchar_t text[32]{};
        GetWindowTextW(dis->hwndItem, text, 32);
        HGDIOBJ oldF = font_ != nullptr ? SelectObject(hdc, font_) : nullptr;
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, fg);
        if (pressed) OffsetRect(&rc, 0, 1);
        DrawTextW(hdc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (oldF != nullptr) SelectObject(hdc, oldF);
    }

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam,
                                     LPARAM lParam) {
        auto* self = reinterpret_cast<QuickAccessPillWindow*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            self = static_cast<QuickAccessPillWindow*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            if (self != nullptr) self->hwnd_ = hwnd;
        }
        if (self != nullptr) {
            return self->handle_msg(msg, wParam, lParam);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    LRESULT handle_msg(UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd_, &ps);
            RECT rc{};
            GetClientRect(hwnd_, &rc);
            HBRUSH bg = CreateSolidBrush(surface_color());
            HPEN pen = CreatePen(PS_SOLID, 2, accent_color());
            HGDIOBJ oldB = bg != nullptr ? SelectObject(hdc, bg) : nullptr;
            HGDIOBJ oldP = pen != nullptr ? SelectObject(hdc, pen) : nullptr;
            RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 14, 14);
            if (oldP != nullptr) SelectObject(hdc, oldP);
            if (oldB != nullptr) SelectObject(hdc, oldB);
            if (pen != nullptr) DeleteObject(pen);
            if (bg != nullptr) DeleteObject(bg);
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_DRAWITEM: {
            const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (dis != nullptr && dis->CtlType == ODT_BUTTON) {
                draw_pill_button(dis);
                return TRUE;
            }
            break;
        }
        case WM_NCHITTEST: {
            POINT pt{static_cast<int>(static_cast<SHORT>(LOWORD(lParam))),
                     static_cast<int>(static_cast<SHORT>(HIWORD(lParam)))};
            ScreenToClient(hwnd_, &pt);
            if (pt.y < 24 && pt.x < 36) {
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case WM_EXITSIZEMOVE:
            snap_to_monitor_edge();
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wParam)) {
            case kBtnSnip:
                if (callbacks_.onCapture) callbacks_.onCapture();
                return 0;
            case kBtnPaste:
                if (callbacks_.onPaste) callbacks_.onPaste();
                return 0;
            case kBtnOpen:
                if (callbacks_.onOpenReader) callbacks_.onOpenReader();
                return 0;
            case kBtnDock:
                if (callbacks_.onOpenSidecar) callbacks_.onOpenSidecar();
                return 0;
            case kBtnHide:
                set_visible(false);
                if (callbacks_.onDismissPill) callbacks_.onDismissPill();
                return 0;
            default:
                break;
            }
            break;
        default:
            break;
        }
        return DefWindowProcW(hwnd_, msg, wParam, lParam);
    }

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND btnSnip_ = nullptr;
    HWND btnPaste_ = nullptr;
    HWND btnOpen_ = nullptr;
    HWND btnDock_ = nullptr;
    HWND btnHide_ = nullptr;
    HFONT font_ = nullptr;
    HBRUSH bgBrush_ = nullptr;
    ThemeId theme_ = ThemeId::WarmCream;
    ReaderLanguage language_ = ReaderLanguage::English;
    Callbacks callbacks_;
};

bool is_tileable_external_window(HWND candidate) {
    if (candidate == nullptr || !IsWindow(candidate) ||
        !IsWindowVisible(candidate) || IsIconic(candidate)) {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(candidate, &pid);
    if (pid == GetCurrentProcessId()) {
        return false;
    }
    const LONG_PTR exStyle = GetWindowLongPtrW(candidate, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0 || (exStyle & WS_EX_NOACTIVATE) != 0) {
        return false;
    }
    const LONG_PTR style = GetWindowLongPtrW(candidate, GWL_STYLE);
    if ((style & WS_THICKFRAME) == 0 && (style & WS_CAPTION) == 0) {
        return false;
    }
    wchar_t cls[64]{};
    GetClassNameW(candidate, cls, 64);
    if (_wcsicmp(cls, L"Progman") == 0 || _wcsicmp(cls, L"WorkerW") == 0 ||
        _wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
        _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
        return false;
    }
    return GetWindowTextLengthW(candidate) > 0;
}

struct ApartmentGuard {
    ApartmentGuard() {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
    }
    ~ApartmentGuard() { winrt::uninit_apartment(); }
    ApartmentGuard(const ApartmentGuard&) = delete;
    ApartmentGuard& operator=(const ApartmentGuard&) = delete;
};

struct OcrJobResult {
    std::uint64_t jobId = 0;
    bool succeeded = false;
    ReadingDocument document;
    std::string errorMessage;
};

std::string utf8_from_wide(const std::wstring& wide) {
    if (wide.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
        nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(),
                        static_cast<int>(wide.size()), out.data(), size,
                        nullptr, nullptr);
    return out;
}

bool copy_utf8_to_clipboard(HWND owner, const std::string& utf8) {
    const std::wstring wide = wide_from_utf8_lossy(utf8);
    if (!OpenClipboard(owner)) {
        return false;
    }
    struct ClipboardCloser {
        ~ClipboardCloser() { CloseClipboard(); }
    } closer;
    if (!EmptyClipboard()) {
        return false;
    }
    const std::size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem == nullptr) {
        return false;
    }
    void* dst = GlobalLock(mem);
    if (dst == nullptr) {
        GlobalFree(mem);
        return false;
    }
    std::memcpy(dst, wide.c_str(), bytes);
    GlobalUnlock(mem);
    if (SetClipboardData(CF_UNICODETEXT, mem) == nullptr) {
        GlobalFree(mem);
        return false;
    }
    return true;
}

std::optional<std::string> try_clipboard_share_code(HWND owner) {
    const auto clipText = WindowsTrayShell::read_clipboard_utf16(owner);
    if (!clipText.has_value() || clipText->size() > 24) {
        return std::nullopt;
    }
    std::string utf8;
    utf8.reserve(clipText->size());
    for (char16_t ch : *clipText) {
        if (ch > 0x7F) {
            return std::nullopt;
        }
        utf8.push_back(static_cast<char>(ch));
    }
    try {
        std::string normalized =
            WindowsPlatformProfileClient::normalize_share_code(utf8);
        if (normalized.size() >= 6 && normalized.size() <= 12) {
            return normalized;
        }
    } catch (const ReaderError&) {
        return std::nullopt;
    }
    return std::nullopt;
}

struct ShareCodeDialogState {
    HWND editHwnd = nullptr;
    bool accepted = false;
    bool done = false;
    std::string code;
};

LRESULT CALLBACK share_code_dialog_proc(HWND hwnd, UINT msg, WPARAM wParam,
                                         LPARAM lParam) {
    auto* state = reinterpret_cast<ShareCodeDialogState*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE: {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    case WM_COMMAND:
        if (state != nullptr) {
            const int id = LOWORD(wParam);
            if (id == IDOK) {
                wchar_t buf[64]{};
                if (state->editHwnd != nullptr) {
                    GetWindowTextW(state->editHwnd, buf,
                                   static_cast<int>(std::size(buf)));
                }
                state->code = utf8_from_wide(buf);
                state->accepted = true;
                state->done = true;
                return 0;
            }
            if (id == IDCANCEL) {
                state->accepted = false;
                state->done = true;
                return 0;
            }
        }
        break;
    case WM_CLOSE:
        if (state != nullptr) {
            state->accepted = false;
            state->done = true;
            return 0;
        }
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

std::optional<std::string> prompt_share_code_dialog(
    HWND parent, const std::string& initialCode) {
    constexpr wchar_t kPromptClassName[] = L"DyslexiaReader.ShareCodePrompt";
    HINSTANCE instance = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &share_code_dialog_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kPromptClassName;
    if (RegisterClassExW(&wc) == 0 &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return std::nullopt;
    }

    constexpr int kDlgW = 390;
    constexpr int kDlgH = 165;
    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
    RECT parentRect{};
    if (parent != nullptr && GetWindowRect(parent, &parentRect)) {
        x = parentRect.left + ((parentRect.right - parentRect.left - kDlgW) / 2);
        y = parentRect.top + ((parentRect.bottom - parentRect.top - kDlgH) / 2);
    }

    ShareCodeDialogState state;
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, kPromptClassName, L"Import Profile by Share Code",
        WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, kDlgW, kDlgH, parent, nullptr,
        instance, &state);
    if (dlg == nullptr) {
        return std::nullopt;
    }

    auto guiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    auto applyFont = [guiFont](HWND child) {
        if (child != nullptr && guiFont != nullptr) {
            SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(guiFont),
                         FALSE);
        }
    };

    HWND label = CreateWindowExW(
        0, L"STATIC",
        L"Enter the Platform share code from the Web Playground:",
        WS_CHILD | WS_VISIBLE, 16, 16, 344, 20, dlg, nullptr, instance, nullptr);
    applyFont(label);

    const std::wstring initialWide = wide_from_utf8_lossy(initialCode);
    state.editHwnd = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", initialWide.c_str(),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_UPPERCASE,
        16, 42, 342, 26, dlg, reinterpret_cast<HMENU>(101), instance, nullptr);
    applyFont(state.editHwnd);

    HWND okBtn = CreateWindowExW(
        0, L"BUTTON", L"Import",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 186, 84, 82, 28,
        dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDOK)), instance,
        nullptr);
    applyFont(okBtn);

    HWND cancelBtn = CreateWindowExW(
        0, L"BUTTON", L"Cancel",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 276, 84, 82, 28,
        dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDCANCEL)), instance,
        nullptr);
    applyFont(cancelBtn);

    const bool parentWasEnabled =
        parent != nullptr && IsWindowEnabled(parent) != FALSE;
    if (parentWasEnabled) {
        EnableWindow(parent, FALSE);
    }

    ShowWindow(dlg, SW_SHOWNORMAL);
    UpdateWindow(dlg);
    if (state.editHwnd != nullptr) {
        SetFocus(state.editHwnd);
        SendMessageW(state.editHwnd, EM_SETSEL, 0, -1);
    }

    MSG msg{};
    bool rePostQuit = false;
    WPARAM quitCode = 0;
    while (!state.done) {
        const BOOL res = GetMessageW(&msg, nullptr, 0, 0);
        if (res <= 0) {
            if (res == 0) {
                rePostQuit = true;
                quitCode = msg.wParam;
            }
            break;
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (parentWasEnabled) {
        EnableWindow(parent, TRUE);
    }
    DestroyWindow(dlg);
    if (parent != nullptr) {
        SetForegroundWindow(parent);
    }
    if (rePostQuit) {
        PostQuitMessage(static_cast<int>(quitCode));
    }
    if (!state.accepted) {
        return std::nullopt;
    }
    return state.code;
}

class AppCoordinator final {
public:
    AppCoordinator(Direct2DTextRenderer& renderer,
                   WindowsScreenCapturer& capturer,
                   TesseractOcrEngine& ocrEngine,
                   ParagraphRebuilder& rebuilder,
                   WindowsTrayShell& tray,
                   JsonReadingProfileStore& profileStore)
        : renderer_(renderer),
          capturer_(capturer),
          ocrEngine_(ocrEngine),
          rebuilder_(rebuilder),
          tray_(tray),
          profileStore_(profileStore) {}

    ~AppCoordinator() { shutdown(); }

    AppCoordinator(const AppCoordinator&) = delete;
    AppCoordinator& operator=(const AppCoordinator&) = delete;

    bool create(HINSTANCE instance, const DesktopUiState& initialState) {
        uiState_ = initialState;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &AppCoordinator::wnd_proc;
        wc.hInstance = instance;
        wc.lpszClassName = kCoordinatorClassName;
        if (RegisterClassExW(&wc) == 0 &&
            GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
        hwnd_ = CreateWindowExW(0, kCoordinatorClassName,
                                L"Dyslexia Reader Coordinator", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, instance, this);
        if (hwnd_ == nullptr) {
            return false;
        }

        QuickAccessPillWindow::Callbacks pillCbs;
        pillCbs.onCapture = [this]() { request_capture(); };
        pillCbs.onPaste = [this]() { read_clipboard(); };
        pillCbs.onOpenReader = [this]() { show_and_focus_reader(); };
        pillCbs.onOpenSidecar = [this]() {
            remember_external_foreground_window();
            switch_layout(DesktopLayoutVariant::SidecarDock);
        };
        pillCbs.onDismissPill = [this]() {
            uiState_.quickAccessPill = false;
            persist_ui_state();
        };
        quickPill_.create(instance, std::move(pillCbs));
        quickPill_.update_theme(renderer_.profile().theme, uiState_.language);
        return true;
    }

    DesktopLayoutVariant active_layout() const noexcept {
        return renderer_.layout_variant();
    }

    ReaderLanguage active_language() const noexcept {
        return renderer_.language();
    }

    bool is_quick_pill_enabled() const noexcept {
        return uiState_.quickAccessPill;
    }

    bool is_auto_tile_enabled() const noexcept {
        return uiState_.autoTileSidecar;
    }

    void remember_external_foreground_window() {
        HWND fg = GetForegroundWindow();
        if (is_tileable_external_window(fg)) {
            lastExternalWindow_ = fg;
        }
    }

    void restore_tiled_companion() {
        if (!savedCompanion_.hasPlacement) {
            return;
        }
        HWND target = savedCompanion_.hwnd;
        WINDOWPLACEMENT original = savedCompanion_.placement;
        savedCompanion_ = {};
        if (target != nullptr && IsWindow(target) && !IsIconic(target)) {
            SetWindowPlacement(target, &original);
        }
    }

    void tile_companion_for_sidecar(const RECT& sidecarRect) {
        if (sidecarRect.right <= sidecarRect.left ||
            sidecarRect.bottom <= sidecarRect.top) {
            restore_tiled_companion();
            return;
        }
        if (!uiState_.autoTileSidecar ||
            renderer_.layout_variant() != DesktopLayoutVariant::SidecarDock ||
            renderer_.is_sidecar_collapsed() ||
            renderer_.mode() == ReaderMode::Focus ||
            !renderer_.is_visible() ||
            (renderer_.hwnd() != nullptr && IsIconic(renderer_.hwnd()))) {
            return;
        }
        remember_external_foreground_window();
        HWND target = lastExternalWindow_;
        if (!is_tileable_external_window(target)) {
            // Find topmost visible external standard window on same monitor
            HMONITOR dockMon =
                MonitorFromRect(&sidecarRect, MONITOR_DEFAULTTONEAREST);
            for (HWND w = GetTopWindow(nullptr); w != nullptr;
                 w = GetWindow(w, GW_HWNDNEXT)) {
                if (is_tileable_external_window(w) &&
                    MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST) == dockMon) {
                    target = w;
                    lastExternalWindow_ = w;
                    break;
                }
            }
        }
        if (!is_tileable_external_window(target)) {
            return;
        }
        HMONITOR mon = MonitorFromRect(&sidecarRect, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (mon == nullptr || !GetMonitorInfoW(mon, &mi)) {
            return;
        }
        // When the sidecar docks on the left, the companion tiles into the
        // space on the right of it (and vice versa).
        const bool dockLeft = renderer_.is_sidecar_dock_left();
        const int availW = dockLeft ? (mi.rcWork.right - sidecarRect.right)
                                    : (sidecarRect.left - mi.rcWork.left);
        const int availH = mi.rcWork.bottom - mi.rcWork.top;
        if (availW < 360 || availH < 280) {
            return;
        }
        const int tileX = dockLeft ? sidecarRect.right : mi.rcWork.left;
        if (!savedCompanion_.hasPlacement || savedCompanion_.hwnd != target) {
            if (savedCompanion_.hasPlacement && savedCompanion_.hwnd != target) {
                restore_tiled_companion();
            }
            WINDOWPLACEMENT wp{};
            wp.length = sizeof(wp);
            if (GetWindowPlacement(target, &wp)) {
                savedCompanion_.hwnd = target;
                savedCompanion_.placement = wp;
                savedCompanion_.hasPlacement = true;
            }
        }
        if (IsZoomed(target)) {
            ShowWindow(target, SW_RESTORE);
        }
        SetLastError(0);
        if (!SetWindowPos(target, nullptr, tileX, mi.rcWork.top,
                          availW, availH, SWP_NOZORDER | SWP_NOACTIVATE)) {
            const DWORD err = GetLastError();
            // UIPI blocks repositioning UAC-elevated source windows from a
            // non-elevated reader. Surface a non-blocking notice and stop
            // retrying instead of silently failing.
            if (err == ERROR_ACCESS_DENIED) {
                renderer_.set_status_message(
                    L"Can't auto-tile that window (it runs as administrator). "
                    L"Move it manually, or turn off Auto-Tile.");
            } else {
                renderer_.set_status_message(
                    L"Couldn't tile the source window beside the sidecar.");
            }
            savedCompanion_ = {};
        }
    }

    void handle_visibility_changed(bool activeVisible) {
        if (!activeVisible) {
            if (!captureActive_) {
                restore_tiled_companion();
            }
            const bool shouldShowPill =
                uiState_.quickAccessPill && !captureActive_;
            quickPill_.set_visible(shouldShowPill);
            return;
        }
        quickPill_.set_visible(false);
        if (renderer_.layout_variant() == DesktopLayoutVariant::SidecarDock &&
            !renderer_.is_sidecar_collapsed() &&
            renderer_.mode() != ReaderMode::Focus &&
            renderer_.hwnd() != nullptr) {
            RECT rc{};
            if (GetWindowRect(renderer_.hwnd(), &rc)) {
                tile_companion_for_sidecar(rc);
            }
        }
    }

    void persist_ui_state() {
        uiState_.mode = renderer_.mode();
        uiState_.layoutVariant = renderer_.layout_variant();
        uiState_.language = renderer_.language();
        uiState_.compactToolbar = renderer_.is_compact_toolbar();
        try {
            profileStore_.save_ui_state(uiState_);
        } catch (const std::exception& error) {
            OutputDebugStringA("UI state save warning: ");
            OutputDebugStringA(error.what());
            OutputDebugStringA("\n");
        }
    }

    void sync_quick_pill_visibility() {
        const bool shouldShow =
            uiState_.quickAccessPill && !renderer_.is_visible() && !captureActive_;
        quickPill_.set_visible(shouldShow);
    }

    void toggle_quick_pill() {
        uiState_.quickAccessPill = !uiState_.quickAccessPill;
        persist_ui_state();
        sync_quick_pill_visibility();
    }

    void toggle_auto_tile() {
        uiState_.autoTileSidecar = !uiState_.autoTileSidecar;
        persist_ui_state();
        if (!uiState_.autoTileSidecar) {
            restore_tiled_companion();
            return;
        }
        if (renderer_.layout_variant() == DesktopLayoutVariant::SidecarDock &&
            renderer_.hwnd() != nullptr) {
            RECT rc{};
            if (GetWindowRect(renderer_.hwnd(), &rc)) {
                tile_companion_for_sidecar(rc);
            }
        }
    }

    void toggle_sidecar_dock_side() {
        uiState_.sidecarDockLeft = !uiState_.sidecarDockLeft;
        renderer_.set_sidecar_dock_left(uiState_.sidecarDockLeft);
        persist_ui_state();
        // Re-tile the companion against the new dock edge if auto-tile is on.
        if (uiState_.autoTileSidecar &&
            renderer_.layout_variant() == DesktopLayoutVariant::SidecarDock &&
            renderer_.hwnd() != nullptr) {
            RECT rc{};
            if (GetWindowRect(renderer_.hwnd(), &rc)) {
                tile_companion_for_sidecar(rc);
            }
        }
        tray_.show_notification(
            L"Sidecar Dock",
            uiState_.sidecarDockLeft ? L"Docked on the left edge."
                                     : L"Docked on the right edge.",
            false);
    }

    bool is_sidecar_dock_left() const noexcept {
        return uiState_.sidecarDockLeft;
    }

    void switch_language(ReaderLanguage lang) {
        ocrEngine_.set_language_tag(ocr_tag_for_language(lang));
        if (renderer_.language() != lang) {
            renderer_.set_language(lang);
        }
        uiState_.language = lang;
        quickPill_.update_theme(renderer_.profile().theme, lang);
        if (showingWelcomeDoc_) {
            renderer_.set_document(build_welcome_document(lang));
        }
        persist_ui_state();

        const wchar_t* label =
            lang == ReaderLanguage::Romanian
                ? L"Rom\u00E2n\u0103 (OCR ron + diacritice \u0103\u00E2\u00EE\u0219\u021B)"
                : (lang == ReaderLanguage::BilingualEnRo
                       ? L"Bilingual Auto (EN + RO)"
                       : L"English (en-US)");
        tray_.show_notification(L"Language Switched", label, false);
    }

    void switch_layout(DesktopLayoutVariant variant) {
        if (variant != DesktopLayoutVariant::SidecarDock) {
            restore_tiled_companion();
        }
        remember_external_foreground_window();
        renderer_.set_layout_variant(variant);
        uiState_.layoutVariant = variant;
        persist_ui_state();
        show_and_focus_reader();
        if (variant == DesktopLayoutVariant::SidecarDock &&
            renderer_.hwnd() != nullptr) {
            RECT rc{};
            if (GetWindowRect(renderer_.hwnd(), &rc)) {
                tile_companion_for_sidecar(rc);
            }
        }

        const wchar_t* layoutName = L"1. Standalone Studio Window (Alt+1)";
        if (variant == DesktopLayoutVariant::FloatingSnippetCard) {
            layoutName = L"2. Context-Anchored In-Situ Snippet (Alt+2)";
        } else if (variant == DesktopLayoutVariant::SidecarDock) {
            layoutName = L"3. 60/40 Split-Screen Sidecar Dock (Alt+3)";
        }
        tray_.show_notification(L"Layout Switched", layoutName, false);
    }

    bool is_any_visible() const {
        return renderer_.is_visible();
    }

    void request_capture() const {
        if (hwnd_ != nullptr) {
            PostMessageW(hwnd_, kMsgStartCapture, 0, 0);
        }
    }

    void read_clipboard() {
        const auto text =
            WindowsTrayShell::read_clipboard_utf16(renderer_.hwnd());
        if (!text.has_value()) {
            tray_.show_notification(
                L"Dyslexia Reader",
                L"Clipboard does not contain readable plain text.", true);
            return;
        }
        showingWelcomeDoc_ = false;
        renderer_.set_document(build_reading_document_from_utf16(*text));
        show_and_focus_reader();
    }

    void toggle_visibility() {
        if (renderer_.is_visible()) {
            renderer_.show(SW_HIDE);
            sync_quick_pill_visibility();
        } else {
            remember_external_foreground_window();
            show_and_focus_reader();
        }
    }

    void toggle_mode() {
        const ReaderMode next = renderer_.mode() == ReaderMode::Focus
                                    ? ReaderMode::Floating
                                    : ReaderMode::Focus;
        renderer_.set_mode(next);
        show_and_focus_reader();
    }

    void open_word_cloud() {
        const auto items = build_word_cloud(renderer_.document(), 45);
        wordCloudWindow_.show(
            renderer_.hwnd(), renderer_.profile().theme, items,
            [this](std::size_t wordIndex, const std::string& word) {
                renderer_.select_word_at_index(wordIndex);
                show_and_focus_reader();
                define_word_text(word);
            });
    }

    void define_selected_word() {
        const auto selected = renderer_.selected_word_utf8();
        if (!selected.has_value()) {
            tray_.show_notification(
                L"Dyslexia Reader",
                L"Click a word (or right-click any word) to look it up.",
                false);
            return;
        }
        define_word_text(*selected);
    }

    void define_word_text(const std::string& word) {
        wordDefWindow_.show_word(
            renderer_.hwnd(), renderer_.profile().theme, word,
            [this](const std::string& spoken) {
                renderer_.speak_text_utf8(spoken);
            });
    }

    void sync_insight_themes(ThemeId theme) {
        wordCloudWindow_.update_theme(theme);
        wordDefWindow_.update_theme(theme);
        quickPill_.update_theme(theme, uiState_.language);
    }

    void open_web_playground() {
        const std::wstring url =
            WindowsPlatformProfileClient::default_web_playground_url();
        const HINSTANCE result = ShellExecuteW(
            renderer_.hwnd(), L"open", url.c_str(), nullptr, nullptr,
            SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(result) <= 32) {
            tray_.show_notification(
                L"Dyslexia Reader",
                L"Could not open the Dyslexia Web Playground in your browser.",
                true);
        }
    }

    void set_cloud_speech_client(std::shared_ptr<ICloudSpeechClient> client) {
        cloudSpeechClient_ = std::move(client);
    }

    void load_saved_auth_session() {
        authSession_ = WindowsPkceAuthClient::load_session_dpapi();
    }

    bool is_usability_study_enabled() const noexcept {
        return uiState_.usabilityStudyOptIn;
    }

    void toggle_usability_study() {
        uiState_.usabilityStudyOptIn = !uiState_.usabilityStudyOptIn;
        studyTtsPlays_ = 0;
        studyWordsSpoken_ = 0;
        studyWordLookups_ = 0;
        studyStartTickMs_ = GetTickCount64();
        persist_ui_state();
        tray_.show_notification(
            L"Usability Study Mode",
            uiState_.usabilityStudyOptIn
                ? L"Opt-in local anonymous study counters enabled (zero PII, zero text saved)."
                : L"Usability study mode disabled and counters cleared.",
            false);
    }

    void record_study_tts_play(std::size_t wordCount) {
        if (!uiState_.usabilityStudyOptIn) return;
        ++studyTtsPlays_;
        studyWordsSpoken_ += wordCount;
    }

    void export_usability_study_json() {
        if (!uiState_.usabilityStudyOptIn) {
            return;
        }
        const auto elapsedSec =
            std::max<ULONGLONG>(1, (GetTickCount64() - studyStartTickMs_) / 1000);
        const auto outPath =
            profileStore_.profile_path().parent_path() / L"usability-study-report.json";
        const auto& p = renderer_.profile();
        std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
        if (out.is_open()) {
            out << "{\n"
                << "  \"schemaVersion\": 1,\n"
                << "  \"privacyGuarantee\": \"Anonymous local-only metrics; zero PII and zero document text.\",\n"
                << "  \"sessionSeconds\": " << elapsedSec << ",\n"
                << "  \"ttsPlays\": " << studyTtsPlays_ << ",\n"
                << "  \"wordsSpoken\": " << studyWordsSpoken_ << ",\n"
                << "  \"wordLookups\": " << studyWordLookups_ << ",\n"
                << "  \"fontSizePt\": " << p.fontSizePt << ",\n"
                << "  \"lineWidthCh\": " << p.lineWidthCh << ",\n"
                << "  \"bionicReading\": " << (p.aids.bionicReading ? "true" : "false") << ",\n"
                << "  \"readingRuler\": " << (p.aids.readingRuler ? "true" : "false") << ",\n"
                << "  \"bimodalHighlighting\": " << (p.aids.bimodalHighlighting ? "true" : "false") << "\n"
                << "}\n";
            out.close();
            tray_.show_notification(
                L"Usability Study Exported",
                L"Saved anonymous report to " + outPath.wstring(), false);
        }
    }

    std::wstring signed_in_label() const {
        if (!authSession_.has_value()) {
            return {};
        }
        const std::string& label =
            !authSession_->email.empty() ? authSession_->email
                                         : authSession_->displayName;
        return wide_from_utf8_lossy(label.empty() ? "Signed In" : label);
    }

    bool is_append_snip_enabled() const noexcept {
        return uiState_.appendNextSnip;
    }

    void toggle_append_snip() {
        uiState_.appendNextSnip = !uiState_.appendNextSnip;
        persist_ui_state();
        tray_.show_notification(
            L"Append Next Snip",
            uiState_.appendNextSnip
                ? L"Append mode ON: new snips/files add pages to your study session."
                : L"Append mode OFF: new snips replace the current document.",
            false);
    }

    bool ensure_cloud_consent(const wchar_t* featureName) {
        if (uiState_.cloudConsentAccepted) {
            return true;
        }
        const std::wstring msg =
            std::wstring(featureName) +
            L" sends the selected text or document transiently to the Dyslexia Reader "
            L"Platform service for cloud neural processing (never stored on disk). "
            L"Offline Tesseract OCR and local Windows TTS remain available anytime.\n\n"
            L"Allow cloud processing for this and future requests?";
        const int choice = MessageBoxW(
            renderer_.hwnd(), msg.c_str(),
            L"Cloud Processing Confirmation",
            MB_YESNO | MB_ICONINFORMATION);
        if (choice == IDYES) {
            uiState_.cloudConsentAccepted = true;
            persist_ui_state();
            return true;
        }
        return false;
    }

    void request_handwriting_snip() {
        if (hwnd_ != nullptr && !shuttingDown_.load()) {
            PostMessageW(hwnd_, kMsgStartHandwritingSnip, 0, 0);
        }
    }

    void open_file_dialog_and_import() {
        const auto picked =
            WindowsDocumentImportClient::open_file_dialog(renderer_.hwnd());
        if (picked.has_value()) {
            import_file_path(*picked);
        }
    }

    void import_file_path(const std::filesystem::path& path) {
        if (!WindowsDocumentImportClient::is_supported_extension(path)) {
            MessageBoxW(
                renderer_.hwnd(),
                L"Supported file types: .txt, .pdf, .docx, .png, .jpg, .jpeg, .webp",
                L"Unsupported File Type", MB_OK | MB_ICONWARNING);
            return;
        }

        const std::wstring ext = path.extension().wstring();
        if (_wcsicmp(ext.c_str(), L".txt") == 0) {
            try {
                ReadingDocument doc =
                    WindowsDocumentImportClient::load_text_file_offline(path);
                apply_imported_document(std::move(doc));
                tray_.show_notification(
                    L"File Opened Offline",
                    L"Loaded " + path.filename().wstring() + L" completely offline.",
                    false);
            } catch (const std::exception& error) {
                MessageBoxW(renderer_.hwnd(),
                            wide_from_utf8_lossy(error.what()).c_str(),
                            L"Open File Error", MB_OK | MB_ICONWARNING);
            }
            return;
        }

        if (!ensure_cloud_consent(L"Cloud Document & Handwriting Extraction")) {
            return;
        }
        if (ocrBusy_.exchange(true)) {
            tray_.show_notification(
                L"Dyslexia Reader",
                L"An extraction or OCR job is already running.", false);
            return;
        }
        if (ocrThread_.joinable()) {
            ocrThread_.join();
        }

        showingWelcomeDoc_ = false;
        renderer_.set_status_message(
            L"Extracting text from file via Platform... "
            L"(offline features remain available if the cloud is unreachable)");
        show_and_focus_reader();

        const std::uint64_t jobId = ++latestJobId_;
        const std::string lang = platform_language_tag(uiState_.language);
        const std::string token =
            authSession_.has_value() ? authSession_->accessToken : std::string{};
        const bool isImg = WindowsDocumentImportClient::is_image_extension(path);

        ocrThread_ = std::thread([this, jobId, path, lang, token, isImg]() {
            OcrJobResult result;
            result.jobId = jobId;
            try {
                WindowsDocumentImportClient client;
                result.document = client.extract_file_remote(
                    path, lang, isImg ? "HANDWRITTEN_IMAGE" : "PRINTED_IMAGE",
                    token);
                result.succeeded = true;
            } catch (const std::exception& error) {
                result.succeeded = false;
                result.errorMessage = error.what();
            }
            {
                std::lock_guard<std::mutex> lock(resultMutex_);
                pendingResult_ = std::move(result);
            }
            if (!shuttingDown_.load() && hwnd_ != nullptr) {
                PostMessageW(hwnd_, kMsgOcrCompleted,
                             static_cast<WPARAM>(jobId), 0);
            }
        });
    }

    void start_pkce_sign_in() {
        if (platformBusy_.exchange(true)) {
            tray_.show_notification(
                L"Dyslexia Reader",
                L"Platform sync or sign-in is already in progress.", false);
            return;
        }
        if (platformThread_.joinable()) {
            platformThread_.join();
        }
        tray_.show_notification(
            L"Account Sign-In (PKCE)",
            L"Opening your browser to authorize Dyslexia Reader Desktop...",
            false);

        platformThread_ = std::thread([this]() {
            PlatformSyncResult result;
            result.kind = PlatformSyncResult::Kind::PkceSignIn;
            try {
                WindowsPkceAuthClient authClient;
                result.authSession = authClient.run_loopback_pkce_sign_in(120);
                WindowsPlatformProfileClient profileClient;
                const auto synced = profileClient.fetch_authenticated_profile(
                    result.authSession->accessToken);
                result.importedProfile = synced.profile;
                result.profileEtag = synced.etag;
            } catch (const std::exception& error) {
                result.errorMessage = error.what();
            }
            {
                std::scoped_lock lock(platformMutex_);
                pendingPlatformResult_ = std::move(result);
            }
            if (!shuttingDown_.load() && hwnd_ != nullptr) {
                PostMessageW(hwnd_, kMsgPlatformCompleted, 0, 0);
            } else {
                platformBusy_.store(false);
            }
        });
    }

    void mark_profile_dirty_for_sync() {
        if (!authSession_.has_value()) {
            return;
        }
        uiState_.profileSyncDirty = true;
        persist_ui_state();
    }

    void sync_profile_now(bool forceOverwriteCloud = false) {
        if (!authSession_.has_value()) {
            start_pkce_sign_in();
            return;
        }
        if (platformBusy_.exchange(true)) {
            tray_.show_notification(
                L"Dyslexia Reader",
                L"Platform sync is already in progress.", false);
            return;
        }
        if (platformThread_.joinable()) {
            platformThread_.join();
        }

        const ReadingProfile localProfile = renderer_.profile();
        const std::string token = authSession_->accessToken;
        const std::string etag = uiState_.profileEtag;
        const bool dirty = uiState_.profileSyncDirty || forceOverwriteCloud;

        platformThread_ = std::thread(
            [this, localProfile, token, etag, dirty, forceOverwriteCloud]() {
                PlatformSyncResult result;
                result.kind = PlatformSyncResult::Kind::AuthenticatedSync;
                try {
                    WindowsPlatformProfileClient client;
                    std::string activeEtag = etag;
                    if (activeEtag.empty() || forceOverwriteCloud) {
                        const auto latest =
                            client.fetch_authenticated_profile(token);
                        activeEtag = latest.etag;
                        if (!dirty) {
                            result.importedProfile = latest.profile;
                            result.profileEtag = latest.etag;
                            {
                                std::scoped_lock lock(platformMutex_);
                                pendingPlatformResult_ = std::move(result);
                            }
                            if (!shuttingDown_.load() && hwnd_ != nullptr) {
                                PostMessageW(hwnd_, kMsgPlatformCompleted, 0, 0);
                            }
                            return;
                        }
                    }
                    const auto putRes = client.put_authenticated_profile(
                        token, localProfile, activeEtag);
                    if (putRes.conflict412) {
                        result.conflict412 = true;
                        const auto latest =
                            client.fetch_authenticated_profile(token);
                        result.importedProfile = latest.profile;
                        result.profileEtag = latest.etag;
                    } else {
                        result.importedProfile = putRes.profile;
                        result.profileEtag = putRes.etag;
                    }
                } catch (const std::exception& error) {
                    result.errorMessage = error.what();
                }
                {
                    std::scoped_lock lock(platformMutex_);
                    pendingPlatformResult_ = std::move(result);
                }
                if (!shuttingDown_.load() && hwnd_ != nullptr) {
                    PostMessageW(hwnd_, kMsgPlatformCompleted, 0, 0);
                } else {
                    platformBusy_.store(false);
                }
            });
    }

    void sign_out_account() {
        WindowsPkceAuthClient::clear_session_dpapi();
        authSession_.reset();
        uiState_.profileEtag.clear();
        uiState_.profileSyncDirty = false;
        persist_ui_state();
        tray_.show_notification(
            L"Signed Out",
            L"Cleared encrypted credentials from Windows Credential Manager.",
            false);
    }

    void prefetch_next_page_tts(const ReadingDocument& doc,
                                const std::string& voiceId) {
        if (!cloudSpeechClient_ || !uiState_.cloudConsentAccepted ||
            doc.pages.size() <= 1 ||
            doc.activePageIndex + 1 >= doc.pages.size()) {
            return;
        }
        const std::u16string nextText = doc.pages[doc.activePageIndex + 1].text;
        if (nextText.empty() || nextText.size() > 2500) {
            return;
        }
        if (prefetchBusy_.exchange(true)) {
            return;
        }
        if (prefetchThread_.joinable()) {
            prefetchThread_.join();
        }
        const std::string resolvedVoice =
            (voiceId == "ro-RO-Wavenet-B" || voiceId == "ro-RO-Standard-B" ||
             voiceId == "en-US-Neural2-F" || voiceId == "en-GB-Neural2-A")
                ? voiceId
                : (uiState_.language == ReaderLanguage::Romanian
                       ? std::string("ro-RO-Wavenet-B")
                       : std::string("en-US-Neural2-F"));
        auto client = cloudSpeechClient_;
        prefetchThread_ = std::thread([this, client, nextText, resolvedVoice]() {
            try {
                CloudSpeechRequest req;
                req.text = nextText;
                req.voiceId = resolvedVoice;
                req.rate = 1.0F;
                (void)client->synthesize(req);
            } catch (...) {
                // Best-effort next-page cache warm only; never surface errors.
            }
            prefetchBusy_.store(false);
        });
    }

    void share_profile_to_platform() {
        if (platformBusy_.exchange(true)) {
            tray_.show_notification(
                L"Dyslexia Reader",
                L"Platform sync is already in progress.", false);
            return;
        }
        if (platformThread_.joinable()) {
            platformThread_.join();
        }
        if (prefetchThread_.joinable()) {
            prefetchThread_.join();
        }
        const ReadingProfile snapshot = renderer_.profile();
        tray_.show_notification(
            L"Dyslexia Reader",
            L"Sharing current reading profile to Platform...", false);

        platformThread_ = std::thread([this, snapshot]() {
            PlatformSyncResult result;
            result.kind = PlatformSyncResult::Kind::Share;
            try {
                WindowsPlatformProfileClient client;
                result.shareCode = client.share_profile(snapshot);
            } catch (const std::exception& error) {
                result.errorMessage = error.what();
            }
            {
                std::scoped_lock lock(platformMutex_);
                pendingPlatformResult_ = std::move(result);
            }
            if (!shuttingDown_.load() && hwnd_ != nullptr) {
                PostMessageW(hwnd_, kMsgPlatformCompleted, 0, 0);
            } else {
                platformBusy_.store(false);
            }
        });
    }

    void import_profile_by_share_code() {
        if (platformBusy_.load()) {
            tray_.show_notification(
                L"Dyslexia Reader",
                L"Platform sync is already in progress.", false);
            return;
        }
        const std::string initialCode =
            try_clipboard_share_code(renderer_.hwnd()).value_or("");
        const auto entered =
            prompt_share_code_dialog(renderer_.hwnd(), initialCode);
        if (!entered.has_value()) {
            return;
        }

        std::string normalizedCode;
        try {
            normalizedCode =
                WindowsPlatformProfileClient::normalize_share_code(*entered);
        } catch (const std::exception& error) {
            MessageBoxW(renderer_.hwnd(),
                        wide_from_utf8_lossy(error.what()).c_str(),
                        L"Invalid Share Code", MB_OK | MB_ICONWARNING);
            return;
        }

        if (platformBusy_.exchange(true)) {
            return;
        }
        if (platformThread_.joinable()) {
            platformThread_.join();
        }
        if (prefetchThread_.joinable()) {
            prefetchThread_.join();
        }
        tray_.show_notification(
            L"Dyslexia Reader",
            L"Downloading reading profile from Platform...", false);

        platformThread_ = std::thread([this, normalizedCode]() {
            PlatformSyncResult result;
            result.kind = PlatformSyncResult::Kind::Import;
            result.shareCode = normalizedCode;
            try {
                WindowsPlatformProfileClient client;
                result.importedProfile =
                    client.fetch_shared_profile(normalizedCode);
            } catch (const std::exception& error) {
                result.errorMessage = error.what();
            }
            {
                std::scoped_lock lock(platformMutex_);
                pendingPlatformResult_ = std::move(result);
            }
            if (!shuttingDown_.load() && hwnd_ != nullptr) {
                PostMessageW(hwnd_, kMsgPlatformCompleted, 0, 0);
            } else {
                platformBusy_.store(false);
            }
        });
    }

    void show_and_focus_reader() {
        quickPill_.set_visible(false);
        if (renderer_.hwnd() != nullptr && IsIconic(renderer_.hwnd())) {
            ShowWindow(renderer_.hwnd(), SW_RESTORE);
        }
        renderer_.show(SW_SHOW);
        if (renderer_.hwnd() != nullptr) {
            SetForegroundWindow(renderer_.hwnd());
        }
    }

    void shutdown() noexcept {
        shuttingDown_.store(true);
        try {
            restore_tiled_companion();
        } catch (...) {
        }
        quickPill_.destroy();
        wordDefWindow_.close();
        wordCloudWindow_.close();
        if (ocrThread_.joinable()) {
            ocrThread_.join();
        }
        if (platformThread_.joinable()) {
            platformThread_.join();
        }
        if (prefetchThread_.joinable()) {
            prefetchThread_.join();
        }
        if (hwnd_ != nullptr) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

private:
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam,
                                     LPARAM lParam) {
        auto* self = reinterpret_cast<AppCoordinator*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            self = static_cast<AppCoordinator*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(self));
            if (self != nullptr) {
                self->hwnd_ = hwnd;
            }
        }
        if (self != nullptr) {
            const LRESULT res = self->handle_message(msg, wParam, lParam);
            if (msg == WM_NCDESTROY) {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                self->hwnd_ = nullptr;
            }
            return res;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    LRESULT handle_message(UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case kMsgStartCapture:
            start_capture_workflow();
            return 0;
        case kMsgOcrCompleted:
            finish_ocr_workflow(static_cast<std::uint64_t>(wParam));
            return 0;
        case kMsgPlatformCompleted:
            finish_platform_workflow();
            return 0;
        case kMsgStartHandwritingSnip:
            start_handwriting_snip_workflow();
            return 0;
        default:
            return DefWindowProcW(hwnd_, msg, wParam, lParam);
        }
    }

    void start_capture_workflow() {
        if (shuttingDown_.load() || captureActive_ || ocrBusy_.load()) {
            if (ocrBusy_.load()) {
                tray_.show_notification(
                    L"Dyslexia Reader",
                    L"OCR is still processing your previous selection.", false);
            }
            return;
        }

        remember_external_foreground_window();
        captureActive_ = true;
        quickPill_.set_visible(false);
        const bool wasVisible = renderer_.is_visible();
        if (wasVisible) {
            renderer_.show(SW_HIDE);
            Sleep(80);
        }

        std::optional<CapturedImage> captured;
        std::string captureError;
        try {
            captured = capturer_.capture_selection();
        } catch (const std::exception& error) {
            captureError = error.what();
        }
        captureActive_ = false;

        if (!captureError.empty()) {
            if (wasVisible) {
                show_and_focus_reader();
            }
            tray_.show_notification(L"Capture Error",
                                    wide_from_utf8_lossy(captureError), true);
            return;
        }

        if (!captured.has_value()) {
            if (wasVisible) {
                show_and_focus_reader();
            } else {
                sync_quick_pill_visibility();
            }
            return;
        }

        if (ocrThread_.joinable()) {
            ocrThread_.join();
        }

        showingWelcomeDoc_ = false;
        renderer_.set_snippet_anchor_rect(captured->desktopBounds);
        renderer_.set_status_message(
            uiState_.language == ReaderLanguage::Romanian
                ? L"Se recunoa\u0219te textul selectat cu Tesseract OCR (Rom\u00E2n\u0103)..."
                : L"Recognizing captured text with Tesseract OCR...");
        show_and_focus_reader();

        const std::uint64_t jobId = ++latestJobId_;
        ocrBusy_.store(true);
        CapturedImage imageCopy = std::move(*captured);

        ocrThread_ = std::thread([this, jobId,
                                  img = std::move(imageCopy)]() mutable {
            OcrJobResult result;
            result.jobId = jobId;
            try {
                const OcrResult ocr = ocrEngine_.recognize(img);
                result.document = rebuilder_.rebuild(ocr);
                result.succeeded = true;
            } catch (const std::exception& error) {
                result.succeeded = false;
                result.errorMessage = error.what();
            }

            {
                std::lock_guard<std::mutex> lock(resultMutex_);
                pendingResult_ = std::move(result);
            }
            if (!shuttingDown_.load() && hwnd_ != nullptr) {
                PostMessageW(hwnd_, kMsgOcrCompleted,
                             static_cast<WPARAM>(jobId), 0);
            }
        });
    }

    void finish_ocr_workflow(std::uint64_t jobId) {
        if (shuttingDown_.load()) {
            return;
        }
        std::optional<OcrJobResult> result;
        {
            std::lock_guard<std::mutex> lock(resultMutex_);
            if (pendingResult_.has_value() && pendingResult_->jobId == jobId) {
                result = std::move(pendingResult_);
                pendingResult_.reset();
            }
        }
        ocrBusy_.store(false);
        if (!result.has_value() || jobId != latestJobId_) {
            return;
        }

        if (!result->succeeded) {
            tray_.show_notification(
                L"OCR Failed", wide_from_utf8_lossy(result->errorMessage), true);
            renderer_.set_status_message(wide_from_utf8_lossy(
                "OCR failed: " + result->errorMessage +
                " (your current text is unchanged)"));
            show_and_focus_reader();
            return;
        }

        if (result->document.text.empty()) {
            tray_.show_notification(
                L"No Text Detected",
                L"No readable text was found in that screen region.", true);
            renderer_.set_status_message(
                L"No readable text detected. Try a larger region with clearer "
                L"text (your current text is unchanged).");
            show_and_focus_reader();
            return;
        }

        renderer_.set_status_message(std::wstring{});
        apply_imported_document(std::move(result->document));
    }

    static std::string platform_language_tag(ReaderLanguage lang) {
        switch (lang) {
        case ReaderLanguage::Romanian:
            return "ro-RO";
        case ReaderLanguage::BilingualEnRo:
            return "bilingual-en-ro";
        case ReaderLanguage::English:
        default:
            return "en-US";
        }
    }

    void apply_imported_document(ReadingDocument incoming) {
        showingWelcomeDoc_ = false;
        // The in-flight status strip is advisory; clear it once real content
        // lands so it never lingers over the reading page.
        renderer_.set_status_message(std::wstring{});
        if (uiState_.appendNextSnip && !renderer_.document().text.empty()) {
            ReadingDocument combined = renderer_.document();
            WindowsDocumentImportClient::append_document_pages(combined, incoming);
            renderer_.set_document(combined);
        } else {
            if (incoming.pages.empty()) {
                incoming.pages.push_back(
                    {1, incoming.text, 1.0F, incoming.reconstructedWords});
                incoming.activePageIndex = 0;
            }
            renderer_.set_document(incoming);
        }
        show_and_focus_reader();
    }

    void start_handwriting_snip_workflow() {
        if (shuttingDown_.load() || captureActive_ || ocrBusy_.load()) {
            return;
        }
        if (!ensure_cloud_consent(L"Handwriting ML OCR Snip")) {
            return;
        }
        remember_external_foreground_window();
        captureActive_ = true;
        quickPill_.set_visible(false);
        const bool wasVisible = renderer_.is_visible();
        if (wasVisible) {
            renderer_.show(SW_HIDE);
            Sleep(80);
        }

        std::optional<CapturedImage> captured;
        try {
            captured = capturer_.capture_selection();
        } catch (...) {
        }
        captureActive_ = false;
        if (!captured.has_value()) {
            if (wasVisible) show_and_focus_reader();
            return;
        }

        if (ocrThread_.joinable()) {
            ocrThread_.join();
        }
        showingWelcomeDoc_ = false;
        renderer_.set_snippet_anchor_rect(captured->desktopBounds);
        renderer_.set_status_message(
            L"Uploading handwritten snip to Platform ML OCR... "
            L"(offline Tesseract fallback if unreachable)");
        show_and_focus_reader();

        const std::uint64_t jobId = ++latestJobId_;
        ocrBusy_.store(true);
        CapturedImage imgCopy = std::move(*captured);
        const std::string lang = platform_language_tag(uiState_.language);
        const std::string token =
            authSession_.has_value() ? authSession_->accessToken : std::string{};

        ocrThread_ = std::thread(
            [this, jobId, img = std::move(imgCopy), lang, token]() mutable {
                OcrJobResult result;
                result.jobId = jobId;
                try {
                    const auto pngBytes =
                        WindowsDocumentImportClient::encode_captured_image_to_png(img);
                    WindowsDocumentImportClient client;
                    result.document = client.extract_bytes_remote(
                        "handwriting-snip.png", "image/png", pngBytes, lang,
                        "trocr", "HANDWRITTEN_IMAGE", token);
                    result.succeeded = true;
                } catch (const std::exception&) {
                    // Graceful offline fallback to local Tesseract OCR
                    try {
                        const OcrResult ocr = ocrEngine_.recognize(img);
                        result.document = rebuilder_.rebuild(ocr);
                        result.succeeded = true;
                    } catch (const std::exception& fallbackErr) {
                        result.succeeded = false;
                        result.errorMessage = fallbackErr.what();
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(resultMutex_);
                    pendingResult_ = std::move(result);
                }
                if (!shuttingDown_.load() && hwnd_ != nullptr) {
                    PostMessageW(hwnd_, kMsgOcrCompleted,
                                 static_cast<WPARAM>(jobId), 0);
                }
            });
    }

    void finish_platform_workflow() {
        std::optional<PlatformSyncResult> result;
        {
            std::scoped_lock lock(platformMutex_);
            result = std::move(pendingPlatformResult_);
            pendingPlatformResult_.reset();
        }
        platformBusy_.store(false);
        if (!result.has_value()) {
            return;
        }
        if (!result->errorMessage.empty()) {
            const std::wstring details = wide_from_utf8_lossy(result->errorMessage);
            tray_.show_notification(L"Platform Sync Unavailable", details, true);
            MessageBoxW(renderer_.hwnd(), details.c_str(),
                        L"Platform Sync Unavailable", MB_OK | MB_ICONWARNING);
            return;
        }

        if (result->kind == PlatformSyncResult::Kind::Share) {
            const bool copied =
                copy_utf8_to_clipboard(renderer_.hwnd(), result->shareCode);
            const std::wstring wideCode = wide_from_utf8_lossy(result->shareCode);
            const std::wstring msg =
                L"Share Code: " + wideCode +
                (copied ? L"\n\nCopied to clipboard. Use \"Load Code\" in the "
                          L"Dyslexia Web Playground to open this profile."
                        : L"\n\nUse \"Load Code\" in the Dyslexia Web "
                          L"Playground to open this profile.");
            tray_.show_notification(
                L"Profile Shared",
                L"Share code " + wideCode +
                    (copied ? L" copied to clipboard." : L" generated."),
                false);
            MessageBoxW(renderer_.hwnd(), msg.c_str(),
                        L"Profile Shared to Platform",
                        MB_OK | MB_ICONINFORMATION);
            return;
        }

        if (result->kind == PlatformSyncResult::Kind::PkceSignIn &&
            result->authSession.has_value()) {
            authSession_ = result->authSession;
            uiState_.profileEtag = result->profileEtag;
            uiState_.profileSyncDirty = false;
            persist_ui_state();
            if (result->importedProfile.has_value()) {
                renderer_.set_profile(*result->importedProfile);
                try {
                    profileStore_.save(*result->importedProfile);
                } catch (...) {
                }
            }
            tray_.show_notification(
                L"Signed In (PKCE)",
                L"Connected account " + signed_in_label() +
                    L" with encrypted DPAPI token storage.",
                false);
            return;
        }

        if (result->kind == PlatformSyncResult::Kind::AuthenticatedSync) {
            if (result->conflict412) {
                const int keepLocal = MessageBoxW(
                    renderer_.hwnd(),
                    L"Your reading profile was updated on another device (HTTP 412 ETag conflict).\n\n"
                    L"Click YES to keep your local Desktop profile and overwrite the cloud copy.\n"
                    L"Click NO to adopt the latest cloud profile locally.",
                    L"Profile Sync Conflict (412)",
                    MB_YESNO | MB_ICONQUESTION);
                if (keepLocal == IDYES) {
                    uiState_.profileEtag = result->profileEtag;
                    persist_ui_state();
                    sync_profile_now(true);
                } else if (result->importedProfile.has_value()) {
                    uiState_.profileEtag = result->profileEtag;
                    uiState_.profileSyncDirty = false;
                    persist_ui_state();
                    renderer_.set_profile(*result->importedProfile);
                    try {
                        profileStore_.save(*result->importedProfile);
                    } catch (...) {
                    }
                }
                return;
            }
            uiState_.profileEtag = result->profileEtag;
            uiState_.profileSyncDirty = false;
            persist_ui_state();
            if (result->importedProfile.has_value()) {
                renderer_.set_profile(*result->importedProfile);
                try {
                    profileStore_.save(*result->importedProfile);
                } catch (...) {
                }
            }
            tray_.show_notification(
                L"Profile Synced",
                L"Synchronized reading profile with Platform (ETag " +
                    wide_from_utf8_lossy(result->profileEtag) + L").",
                false);
            return;
        }

        if (result->importedProfile.has_value()) {
            renderer_.set_profile(*result->importedProfile);
            try {
                profileStore_.save(*result->importedProfile);
            } catch (const std::exception& error) {
                OutputDebugStringA("Profile save warning: ");
                OutputDebugStringA(error.what());
                OutputDebugStringA("\n");
            }
            show_and_focus_reader();
            tray_.show_notification(
                L"Profile Imported",
                L"Applied Platform share code " +
                    wide_from_utf8_lossy(result->shareCode) + L".",
                false);
        }
    }

    struct PlatformSyncResult {
        enum class Kind { Import, Share, PkceSignIn, AuthenticatedSync };
        Kind kind = Kind::Import;
        std::string shareCode;
        std::optional<ReadingProfile> importedProfile;
        std::optional<StoredAuthSession> authSession;
        std::string profileEtag;
        bool conflict412 = false;
        std::string errorMessage;
    };

    Direct2DTextRenderer& renderer_;
    WindowsScreenCapturer& capturer_;
    TesseractOcrEngine& ocrEngine_;
    ParagraphRebuilder& rebuilder_;
    WindowsTrayShell& tray_;
    JsonReadingProfileStore& profileStore_;

    HWND hwnd_ = nullptr;
    bool captureActive_ = false;
    std::atomic_bool ocrBusy_{false};
    std::atomic_bool shuttingDown_{false};
    std::uint64_t latestJobId_ = 0;
    std::mutex resultMutex_;
    std::optional<OcrJobResult> pendingResult_;
    std::thread ocrThread_;
    std::atomic_bool platformBusy_{false};
    std::mutex platformMutex_;
    std::optional<PlatformSyncResult> pendingPlatformResult_;
    std::thread platformThread_;
    std::shared_ptr<FastWordLookupClient> wordLookupClient_ =
        std::make_shared<FastWordLookupClient>();
    WordCloudWindow wordCloudWindow_;
    WordDefinitionWindow wordDefWindow_{wordLookupClient_};
    struct SavedCompanionState {
        HWND hwnd = nullptr;
        WINDOWPLACEMENT placement{};
        bool hasPlacement = false;
    };

    QuickAccessPillWindow quickPill_;
    DesktopUiState uiState_{};
    std::optional<StoredAuthSession> authSession_;
    std::shared_ptr<ICloudSpeechClient> cloudSpeechClient_;
    std::atomic_bool prefetchBusy_{false};
    std::thread prefetchThread_;
    HWND lastExternalWindow_ = nullptr;
    SavedCompanionState savedCompanion_{};
    bool showingWelcomeDoc_ = true;
    std::size_t studyTtsPlays_ = 0;
    std::size_t studyWordsSpoken_ = 0;
    std::size_t studyWordLookups_ = 0;
    ULONGLONG studyStartTickMs_ = GetTickCount64();
};

bool has_minimized_flag(PWSTR cmdLine) {
    if (cmdLine == nullptr) {
        return false;
    }
    const std::wstring args(cmdLine);
    return args.find(L"--minimized") != std::wstring::npos ||
           args.find(L"--tray") != std::wstring::npos;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmdLine,
                    int showCommand) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    try {
        ApartmentGuard apartment;

        FontResourceLoader fontLoader(instance);
        std::unique_ptr<WindowsCloudSpeechClient> rawCloudClient;
        std::unique_ptr<WindowsAudioCache> audioCache;
        std::shared_ptr<ICloudSpeechClient> cachingCloudClient;
        std::unique_ptr<WindowsSpeechEngine> speechEngine;
        try {
            rawCloudClient = std::make_unique<WindowsCloudSpeechClient>(
                WindowsPlatformProfileClient::default_platform_base_url(),
                []() -> std::string {
                    auto session = WindowsPkceAuthClient::load_session_dpapi();
                    if (!session.has_value()) {
                        return std::string{};
                    }
                    WindowsPkceAuthClient authClient;
                    session = authClient.refresh_session_if_needed(*session);
                    return session.has_value() ? session->accessToken
                                               : std::string{};
                });
            audioCache = std::make_unique<WindowsAudioCache>();
            cachingCloudClient = std::make_shared<CachingCloudSpeechClient>(
                *rawCloudClient, *audioCache, "platform-v1");
            speechEngine = std::make_unique<WindowsSpeechEngine>(
                cachingCloudClient);
        } catch (const std::exception& error) {
            OutputDebugStringA("Speech engine initialization warning: ");
            OutputDebugStringA(error.what());
            OutputDebugStringA("\n");
        }

        JsonReadingProfileStore profileStore;
        const ReadingProfile initialProfile =
            profileStore.load().value_or(ReadingProfile{});
        const DesktopUiState initialUiState = profileStore.load_ui_state();

        TesseractOcrEngine ocrEngine(
            ocr_tag_for_language(initialUiState.language));
        ParagraphRebuilder rebuilder;
        WindowsScreenCapturer capturer;
        Direct2DTextRenderer renderer(fontLoader, speechEngine.get());
        WindowsTrayShell tray;
        AppCoordinator coordinator(renderer, capturer, ocrEngine, rebuilder,
                                   tray, profileStore);

        if (!coordinator.create(instance, initialUiState)) {
            MessageBoxW(nullptr,
                        L"Could not initialize the Dyslexia Reader message coordinator.",
                        L"Dyslexia Reader", MB_OK | MB_ICONERROR);
            return 1;
        }
        coordinator.set_cloud_speech_client(cachingCloudClient);
        coordinator.load_saved_auth_session();

        renderer.set_hide_on_close(true);
        renderer.set_profile(initialProfile);
        renderer.set_compact_toolbar(initialUiState.compactToolbar);
        renderer.set_language(initialUiState.language);
        renderer.set_layout_variant(initialUiState.layoutVariant);
        renderer.set_sidecar_dock_left(initialUiState.sidecarDockLeft);
        renderer.set_mode(initialUiState.mode);
        renderer.set_document(build_welcome_document(initialUiState.language));

        renderer.set_on_profile_changed(
            [&profileStore, &coordinator](const ReadingProfile& updated) {
                coordinator.sync_insight_themes(updated.theme);
                try {
                    profileStore.save(updated);
                } catch (const std::exception& error) {
                    OutputDebugStringA("Profile save warning: ");
                    OutputDebugStringA(error.what());
                    OutputDebugStringA("\n");
                }
                coordinator.mark_profile_dirty_for_sync();
            });
        renderer.set_on_mode_changed([&coordinator](ReaderMode mode) {
            if (mode == ReaderMode::Focus) {
                coordinator.restore_tiled_companion();
            }
            coordinator.persist_ui_state();
        });
        renderer.set_on_language_changed(
            [&coordinator](ReaderLanguage lang) {
                coordinator.switch_language(lang);
            });
        renderer.set_on_compact_toolbar_changed([&coordinator](bool) {
            coordinator.persist_ui_state();
        });
        renderer.set_on_visibility_changed([&coordinator](bool visible) {
            coordinator.handle_visibility_changed(visible);
        });
        renderer.set_on_sidecar_bounds_changed(
            [&coordinator](const RECT& sidecarRect) {
                coordinator.tile_companion_for_sidecar(sidecarRect);
            });
        renderer.set_on_capture_requested(
            [&coordinator]() { coordinator.request_capture(); });
        renderer.set_on_clipboard_requested(
            [&coordinator]() { coordinator.read_clipboard(); });
        renderer.set_on_import_share_code_requested(
            [&coordinator]() { coordinator.import_profile_by_share_code(); });
        renderer.set_on_share_profile_requested(
            [&coordinator]() { coordinator.share_profile_to_platform(); });
        renderer.set_on_open_web_playground_requested(
            [&coordinator]() { coordinator.open_web_playground(); });
        renderer.set_on_define_word_requested(
            [&coordinator]() { coordinator.define_selected_word(); });
        renderer.set_on_word_cloud_requested(
            [&coordinator]() { coordinator.open_word_cloud(); });
        renderer.set_on_switch_layout_requested(
            [&coordinator](DesktopLayoutVariant v) {
                coordinator.switch_layout(v);
            });
        renderer.set_on_open_file_requested(
            [&coordinator]() { coordinator.open_file_dialog_and_import(); });
        renderer.set_on_file_dropped([&coordinator](const std::wstring& path) {
            coordinator.import_file_path(std::filesystem::path(path));
        });
        renderer.set_on_handwriting_snip_requested(
            [&coordinator]() { coordinator.request_handwriting_snip(); });
        renderer.set_on_toggle_append_snip_requested(
            [&coordinator]() { coordinator.toggle_append_snip(); });
        renderer.set_is_append_snip_enabled(
            [&coordinator]() { return coordinator.is_append_snip_enabled(); });
        renderer.set_on_pkce_sign_in_requested(
            [&coordinator]() { coordinator.start_pkce_sign_in(); });
        renderer.set_on_sync_profile_now_requested(
            [&coordinator]() { coordinator.sync_profile_now(false); });
        renderer.set_on_sign_out_requested(
            [&coordinator]() { coordinator.sign_out_account(); });
        renderer.set_signed_in_account_label(
            [&coordinator]() { return coordinator.signed_in_label(); });
        renderer.set_on_before_cloud_speech([&coordinator]() {
            return coordinator.ensure_cloud_consent(L"Cloud Neural Speech");
        });
        renderer.set_on_cloud_speech_started(
            [&coordinator](const ReadingDocument& doc, const std::string& voiceId) {
                coordinator.record_study_tts_play(doc.words.size());
                coordinator.prefetch_next_page_tts(doc, voiceId);
            });
        renderer.set_on_toggle_usability_study_requested(
            [&coordinator]() { coordinator.toggle_usability_study(); });
        renderer.set_is_usability_study_enabled(
            [&coordinator]() { return coordinator.is_usability_study_enabled(); });
        renderer.set_on_export_usability_study_requested(
            [&coordinator]() { coordinator.export_usability_study_json(); });

        renderer.create_reader_window(instance);
        renderer.set_language(initialUiState.language);
        if (initialUiState.layoutVariant !=
            DesktopLayoutVariant::StandaloneWindow) {
            renderer.set_layout_variant(initialUiState.layoutVariant);
        }

        TrayCallbacks trayCallbacks;
        trayCallbacks.onCaptureRequested = [&coordinator]() {
            coordinator.request_capture();
        };
        trayCallbacks.onClipboardRequested = [&coordinator]() {
            coordinator.read_clipboard();
        };
        trayCallbacks.onToggleVisibilityRequested = [&coordinator]() {
            coordinator.toggle_visibility();
        };
        trayCallbacks.onToggleModeRequested = [&coordinator]() {
            coordinator.toggle_mode();
        };
        trayCallbacks.onImportShareCodeRequested = [&coordinator]() {
            coordinator.import_profile_by_share_code();
        };
        trayCallbacks.onShareProfileRequested = [&coordinator]() {
            coordinator.share_profile_to_platform();
        };
        trayCallbacks.onOpenWebPlaygroundRequested = [&coordinator]() {
            coordinator.open_web_playground();
        };
        trayCallbacks.onExitRequested = []() { PostQuitMessage(0); };
        trayCallbacks.isReaderVisible = [&coordinator]() {
            return coordinator.is_any_visible();
        };
        trayCallbacks.currentMode = [&renderer]() { return renderer.mode(); };
        trayCallbacks.onSwitchLayoutRequested = [&coordinator](DesktopLayoutVariant v) {
            coordinator.switch_layout(v);
        };
        trayCallbacks.currentLayoutVariant = [&coordinator]() {
            return coordinator.active_layout();
        };
        trayCallbacks.onSwitchLanguageRequested =
            [&coordinator](ReaderLanguage lang) {
                coordinator.switch_language(lang);
            };
        trayCallbacks.currentLanguage = [&coordinator]() {
            return coordinator.active_language();
        };
        trayCallbacks.onToggleQuickPillRequested = [&coordinator]() {
            coordinator.toggle_quick_pill();
        };
        trayCallbacks.isQuickPillEnabled = [&coordinator]() {
            return coordinator.is_quick_pill_enabled();
        };
        trayCallbacks.onToggleAutoTileRequested = [&coordinator]() {
            coordinator.toggle_auto_tile();
        };
        trayCallbacks.isAutoTileEnabled = [&coordinator]() {
            return coordinator.is_auto_tile_enabled();
        };
        trayCallbacks.onToggleDockSideRequested = [&coordinator]() {
            coordinator.toggle_sidecar_dock_side();
        };
        trayCallbacks.isDockLeft = [&coordinator]() {
            return coordinator.is_sidecar_dock_left();
        };
        trayCallbacks.onShowShortcutsRequested = [&renderer]() {
            renderer.show_shortcut_help_overlay();
        };
        trayCallbacks.onOpenFileRequested = [&coordinator]() {
            coordinator.open_file_dialog_and_import();
        };
        trayCallbacks.onHandwritingSnipRequested = [&coordinator]() {
            coordinator.request_handwriting_snip();
        };
        trayCallbacks.onToggleAppendSnipRequested = [&coordinator]() {
            coordinator.toggle_append_snip();
        };
        trayCallbacks.isAppendSnipEnabled = [&coordinator]() {
            return coordinator.is_append_snip_enabled();
        };

        if (!tray.create(instance, std::move(trayCallbacks))) {
            OutputDebugStringA(
                "Warning: System tray icon or global hotkeys could not be created.\n");
        }

        if (!tray.hotkey_warnings().empty()) {
            std::string combined;
            for (const auto& warning : tray.hotkey_warnings()) {
                OutputDebugStringA((warning + "\n").c_str());
                if (!combined.empty()) {
                    combined += "\n";
                }
                combined += warning;
            }
            tray.show_notification(L"Hotkey Conflict",
                                   wide_from_utf8_lossy(combined), true);
        }

        (void)showCommand;
        if (!has_minimized_flag(cmdLine)) {
            coordinator.show_and_focus_reader();
        } else {
            coordinator.sync_quick_pill_visibility();
        }

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        coordinator.shutdown();
        tray.destroy();
        if (renderer.hwnd() != nullptr && IsWindow(renderer.hwnd())) {
            renderer.set_hide_on_close(false);
            DestroyWindow(renderer.hwnd());
        }
        return static_cast<int>(msg.wParam);
    } catch (const std::exception& error) {
        MessageBoxA(nullptr, error.what(), "Dyslexia Reader Error",
                    MB_OK | MB_ICONERROR);
        return 1;
    }
}
