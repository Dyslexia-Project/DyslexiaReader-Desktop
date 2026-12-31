#pragma once

// Minimal Windows UI Automation provider for the Direct2D reading canvas.
//
// The Direct2D text canvas draws glyphs directly, so without a UIA provider
// screen readers (NVDA / Narrator) see an empty HWND. This exposes the
// rendered document as a read-only UIA Document control with a Text pattern so
// assistive technology can read, navigate, and report a caret/selection over
// the full UTF-16 reading text.
//
// Design notes (MSVC / classic Win32 COM):
//   * Hand-rolled IUnknown refcounting with InterlockedIncrement/Decrement.
//   * No ATL/WRL dependency for the COM objects themselves; the renderer owns a
//     single provider instance and releases it on teardown.
//   * The provider never stores a copy of the document. It pulls the current
//     UTF-16 text through a std::function supplied by the renderer, so text is
//     always current and there is no cross-thread document duplication.
//   * All UIA calls arrive on the UI thread via WM_GETOBJECT, matching the
//     thread that owns the renderer document.

#include <windows.h>
#include <uiautomation.h>

#include <atomic>
#include <functional>
#include <string>

namespace dyslexia_reader::windows {

// Pulls the current reading text as UTF-16 (std::wstring). Must be callable on
// the UI thread; returns a snapshot copy.
using UiaTextAccessor = std::function<std::wstring()>;

class UiaTextProvider : public IRawElementProviderSimple,
                        public ITextProvider {
public:
    UiaTextProvider(HWND canvas, UiaTextAccessor textAccessor);

    UiaTextProvider(const UiaTextProvider&) = delete;
    UiaTextProvider& operator=(const UiaTextProvider&) = delete;

    // Called by the renderer when the owning window is destroyed so the
    // provider stops touching the HWND even if AT still holds a reference.
    void detach() noexcept { canvas_ = nullptr; }

    // Current document text snapshot (UTF-16). Safe to call on the UI thread.
    std::wstring current_text() const;

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppInterface) override;
    IFACEMETHODIMP_(ULONG) AddRef() override;
    IFACEMETHODIMP_(ULONG) Release() override;

    // IRawElementProviderSimple
    IFACEMETHODIMP get_ProviderOptions(ProviderOptions* pRetVal) override;
    IFACEMETHODIMP GetPatternProvider(PATTERNID patternId,
                                      IUnknown** pRetVal) override;
    IFACEMETHODIMP GetPropertyValue(PROPERTYID propertyId,
                                    VARIANT* pRetVal) override;
    IFACEMETHODIMP get_HostRawElementProvider(
        IRawElementProviderSimple** pRetVal) override;

    // ITextProvider
    IFACEMETHODIMP GetSelection(SAFEARRAY** pRetVal) override;
    IFACEMETHODIMP GetVisibleRanges(SAFEARRAY** pRetVal) override;
    IFACEMETHODIMP RangeFromChild(IRawElementProviderSimple* childElement,
                                  ITextRangeProvider** pRetVal) override;
    IFACEMETHODIMP RangeFromPoint(UiaPoint point,
                                  ITextRangeProvider** pRetVal) override;
    IFACEMETHODIMP get_DocumentRange(ITextRangeProvider** pRetVal) override;
    IFACEMETHODIMP get_SupportedTextSelection(
        SupportedTextSelection* pRetVal) override;

protected:
    virtual ~UiaTextProvider() = default;

private:

    std::atomic<ULONG> refCount_{1};
    HWND canvas_ = nullptr;
    UiaTextAccessor textAccessor_;
};

// A contiguous [start, end) span over the provider's text, exposed to UIA.
class UiaTextRange final : public ITextRangeProvider {
public:
    UiaTextRange(UiaTextProvider* owner, int start, int end);

    UiaTextRange(const UiaTextRange&) = delete;
    UiaTextRange& operator=(const UiaTextRange&) = delete;

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppInterface) override;
    IFACEMETHODIMP_(ULONG) AddRef() override;
    IFACEMETHODIMP_(ULONG) Release() override;

    // ITextRangeProvider
    IFACEMETHODIMP Clone(ITextRangeProvider** pRetVal) override;
    IFACEMETHODIMP Compare(ITextRangeProvider* range, BOOL* pRetVal) override;
    IFACEMETHODIMP CompareEndpoints(TextPatternRangeEndpoint endpoint,
                                    ITextRangeProvider* targetRange,
                                    TextPatternRangeEndpoint targetEndpoint,
                                    int* pRetVal) override;
    IFACEMETHODIMP ExpandToEnclosingUnit(TextUnit unit) override;
    IFACEMETHODIMP FindAttribute(TEXTATTRIBUTEID attributeId, VARIANT val,
                                 BOOL backward,
                                 ITextRangeProvider** pRetVal) override;
    IFACEMETHODIMP FindText(BSTR text, BOOL backward, BOOL ignoreCase,
                            ITextRangeProvider** pRetVal) override;
    IFACEMETHODIMP GetAttributeValue(TEXTATTRIBUTEID attributeId,
                                     VARIANT* pRetVal) override;
    IFACEMETHODIMP GetBoundingRectangles(SAFEARRAY** pRetVal) override;
    IFACEMETHODIMP GetEnclosingElement(
        IRawElementProviderSimple** pRetVal) override;
    IFACEMETHODIMP GetText(int maxLength, BSTR* pRetVal) override;
    IFACEMETHODIMP Move(TextUnit unit, int count, int* pRetVal) override;
    IFACEMETHODIMP MoveEndpointByUnit(TextPatternRangeEndpoint endpoint,
                                      TextUnit unit, int count,
                                      int* pRetVal) override;
    IFACEMETHODIMP MoveEndpointByRange(
        TextPatternRangeEndpoint endpoint, ITextRangeProvider* targetRange,
        TextPatternRangeEndpoint targetEndpoint) override;
    IFACEMETHODIMP Select() override;
    IFACEMETHODIMP AddToSelection() override;
    IFACEMETHODIMP RemoveFromSelection() override;
    IFACEMETHODIMP ScrollIntoView(BOOL alignToTop) override;
    IFACEMETHODIMP GetChildren(SAFEARRAY** pRetVal) override;

private:
    ~UiaTextRange();

    // Clamp [start_, end_] to the current text length.
    void clamp_to_text();

    std::atomic<ULONG> refCount_{1};
    UiaTextProvider* owner_ = nullptr;  // strong reference (AddRef in ctor)
    int start_ = 0;
    int end_ = 0;
};

}  // namespace dyslexia_reader::windows
