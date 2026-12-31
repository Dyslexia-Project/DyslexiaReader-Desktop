#include "dyslexia_reader/windows/uia_text_provider.hpp"

#include <oleauto.h>

#include <algorithm>
#include <cwctype>
#include <new>
#include <utility>

namespace dyslexia_reader::windows {

namespace {

// Clamp a signed index into [0, length].
int clamp_index(int value, int length) {
    if (value < 0) return 0;
    if (value > length) return length;
    return value;
}

}  // namespace

// ============================================================================
// UiaTextProvider
// ============================================================================

UiaTextProvider::UiaTextProvider(HWND canvas, UiaTextAccessor textAccessor)
    : canvas_(canvas), textAccessor_(std::move(textAccessor)) {}

std::wstring UiaTextProvider::current_text() const {
    if (!textAccessor_) {
        return std::wstring{};
    }
    return textAccessor_();
}

IFACEMETHODIMP UiaTextProvider::QueryInterface(REFIID riid,
                                               void** ppInterface) {
    if (ppInterface == nullptr) {
        return E_POINTER;
    }
    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(IRawElementProviderSimple)) {
        *ppInterface = static_cast<IRawElementProviderSimple*>(this);
    } else if (riid == __uuidof(ITextProvider)) {
        *ppInterface = static_cast<ITextProvider*>(this);
    } else {
        *ppInterface = nullptr;
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

IFACEMETHODIMP_(ULONG) UiaTextProvider::AddRef() {
    return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
}

IFACEMETHODIMP_(ULONG) UiaTextProvider::Release() {
    const ULONG newCount = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (newCount == 0) {
        delete this;
    }
    return newCount;
}

IFACEMETHODIMP UiaTextProvider::get_ProviderOptions(ProviderOptions* pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = static_cast<ProviderOptions>(
        ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
    return S_OK;
}

IFACEMETHODIMP UiaTextProvider::GetPatternProvider(PATTERNID patternId,
                                                   IUnknown** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = nullptr;
    if (patternId == UIA_TextPatternId) {
        *pRetVal = static_cast<ITextProvider*>(this);
        AddRef();
    }
    return S_OK;
}

IFACEMETHODIMP UiaTextProvider::GetPropertyValue(PROPERTYID propertyId,
                                                 VARIANT* pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    VariantInit(pRetVal);
    if (propertyId == UIA_ControlTypePropertyId) {
        pRetVal->vt = VT_I4;
        pRetVal->lVal = UIA_DocumentControlTypeId;
    } else if (propertyId == UIA_NamePropertyId) {
        pRetVal->bstrVal = SysAllocString(L"Dyslexia Reader Document");
        pRetVal->vt = (pRetVal->bstrVal != nullptr) ? VT_BSTR : VT_EMPTY;
    } else if (propertyId == UIA_IsControlElementPropertyId ||
               propertyId == UIA_IsContentElementPropertyId ||
               propertyId == UIA_IsTextPatternAvailablePropertyId ||
               propertyId == UIA_IsKeyboardFocusablePropertyId) {
        pRetVal->vt = VT_BOOL;
        pRetVal->boolVal = VARIANT_TRUE;
    } else if (propertyId == UIA_IsEnabledPropertyId) {
        pRetVal->vt = VT_BOOL;
        pRetVal->boolVal = VARIANT_TRUE;
    }
    // VT_EMPTY (default) tells UIA to use the default/host value.
    return S_OK;
}

IFACEMETHODIMP UiaTextProvider::get_HostRawElementProvider(
    IRawElementProviderSimple** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = nullptr;
    if (canvas_ == nullptr) {
        return S_OK;
    }
    // Lets UIA merge in host-window properties (bounding rect, focus, etc.).
    return UiaHostProviderFromHwnd(canvas_, pRetVal);
}

IFACEMETHODIMP UiaTextProvider::GetSelection(SAFEARRAY** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    // Expose a degenerate caret range at the document start. The canvas has no
    // editable caret, so a zero-length range keeps Narrator's "say all" happy
    // without claiming a text selection the UI does not have.
    *pRetVal = SafeArrayCreateVector(VT_UNKNOWN, 0, 1);
    if (*pRetVal == nullptr) {
        return E_OUTOFMEMORY;
    }
    auto* range = new (std::nothrow) UiaTextRange(this, 0, 0);
    if (range == nullptr) {
        SafeArrayDestroy(*pRetVal);
        *pRetVal = nullptr;
        return E_OUTOFMEMORY;
    }
    LONG index = 0;
    const HRESULT hr = SafeArrayPutElement(
        *pRetVal, &index, static_cast<ITextRangeProvider*>(range));
    range->Release();
    if (FAILED(hr)) {
        SafeArrayDestroy(*pRetVal);
        *pRetVal = nullptr;
        return hr;
    }
    return S_OK;
}

IFACEMETHODIMP UiaTextProvider::GetVisibleRanges(SAFEARRAY** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    const int length = static_cast<int>(current_text().size());
    *pRetVal = SafeArrayCreateVector(VT_UNKNOWN, 0, 1);
    if (*pRetVal == nullptr) {
        return E_OUTOFMEMORY;
    }
    auto* range = new (std::nothrow) UiaTextRange(this, 0, length);
    if (range == nullptr) {
        SafeArrayDestroy(*pRetVal);
        *pRetVal = nullptr;
        return E_OUTOFMEMORY;
    }
    LONG index = 0;
    const HRESULT hr = SafeArrayPutElement(
        *pRetVal, &index, static_cast<ITextRangeProvider*>(range));
    range->Release();
    if (FAILED(hr)) {
        SafeArrayDestroy(*pRetVal);
        *pRetVal = nullptr;
        return hr;
    }
    return S_OK;
}

IFACEMETHODIMP UiaTextProvider::RangeFromChild(
    IRawElementProviderSimple* /*childElement*/, ITextRangeProvider** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    // No child elements: hand back the full document range.
    return get_DocumentRange(pRetVal);
}

IFACEMETHODIMP UiaTextProvider::RangeFromPoint(UiaPoint /*point*/,
                                               ITextRangeProvider** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    // Hit-testing to an exact glyph is not implemented; a degenerate range at
    // the document start is a valid, safe response.
    *pRetVal = new (std::nothrow) UiaTextRange(this, 0, 0);
    return (*pRetVal != nullptr) ? S_OK : E_OUTOFMEMORY;
}

IFACEMETHODIMP UiaTextProvider::get_DocumentRange(
    ITextRangeProvider** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    const int length = static_cast<int>(current_text().size());
    *pRetVal = new (std::nothrow) UiaTextRange(this, 0, length);
    return (*pRetVal != nullptr) ? S_OK : E_OUTOFMEMORY;
}

IFACEMETHODIMP UiaTextProvider::get_SupportedTextSelection(
    SupportedTextSelection* pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    // Read-only reading surface: no user-driven selection.
    *pRetVal = SupportedTextSelection_None;
    return S_OK;
}

// ============================================================================
// UiaTextRange
// ============================================================================

UiaTextRange::UiaTextRange(UiaTextProvider* owner, int start, int end)
    : owner_(owner), start_(start), end_(end) {
    if (owner_ != nullptr) {
        owner_->AddRef();
    }
    if (end_ < start_) {
        std::swap(start_, end_);
    }
    clamp_to_text();
}

UiaTextRange::~UiaTextRange() {
    if (owner_ != nullptr) {
        owner_->Release();
        owner_ = nullptr;
    }
}

void UiaTextRange::clamp_to_text() {
    const int length =
        (owner_ != nullptr) ? static_cast<int>(owner_->current_text().size())
                            : 0;
    start_ = clamp_index(start_, length);
    end_ = clamp_index(end_, length);
    if (end_ < start_) {
        end_ = start_;
    }
}

// Private marker IID used to safely identify our own UiaTextRange instances
// before downcasting caller-supplied ITextRangeProvider* COM pointers.
// {9B6A124E-42B7-4E3A-9C3A-88D0C6B2F711}
constexpr GUID kIidUiaTextRange = {
    0x9b6a124e, 0x42b7, 0x4e3a,
    {0x9c, 0x3a, 0x88, 0xd0, 0xc6, 0xb2, 0xf7, 0x11}};

UiaTextRange* try_unwrap_range(ITextRangeProvider* range) {
    if (range == nullptr) {
        return nullptr;
    }
    void* raw = nullptr;
    if (FAILED(range->QueryInterface(kIidUiaTextRange, &raw)) || raw == nullptr) {
        return nullptr;
    }
    auto* unwrapped = static_cast<UiaTextRange*>(raw);
    unwrapped->Release();
    return unwrapped;
}

IFACEMETHODIMP UiaTextRange::QueryInterface(REFIID riid, void** ppInterface) {
    if (ppInterface == nullptr) {
        return E_POINTER;
    }
    if (riid == kIidUiaTextRange) {
        *ppInterface = this;
        AddRef();
        return S_OK;
    }
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ITextRangeProvider)) {
        *ppInterface = static_cast<ITextRangeProvider*>(this);
    } else {
        *ppInterface = nullptr;
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

IFACEMETHODIMP_(ULONG) UiaTextRange::AddRef() {
    return refCount_.fetch_add(1, std::memory_order_relaxed) + 1;
}

IFACEMETHODIMP_(ULONG) UiaTextRange::Release() {
    const ULONG newCount = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (newCount == 0) {
        delete this;
    }
    return newCount;
}

IFACEMETHODIMP UiaTextRange::Clone(ITextRangeProvider** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = new (std::nothrow) UiaTextRange(owner_, start_, end_);
    return (*pRetVal != nullptr) ? S_OK : E_OUTOFMEMORY;
}

IFACEMETHODIMP UiaTextRange::Compare(ITextRangeProvider* range,
                                     BOOL* pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = FALSE;
    auto* other = try_unwrap_range(range);
    if (other != nullptr && other->owner_ == owner_ &&
        other->start_ == start_ && other->end_ == end_) {
        *pRetVal = TRUE;
    }
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::CompareEndpoints(
    TextPatternRangeEndpoint endpoint, ITextRangeProvider* targetRange,
    TextPatternRangeEndpoint targetEndpoint, int* pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    auto* other = try_unwrap_range(targetRange);
    if (other == nullptr) {
        return E_INVALIDARG;
    }
    const int a = (endpoint == TextPatternRangeEndpoint_Start) ? start_ : end_;
    const int b = (targetEndpoint == TextPatternRangeEndpoint_Start)
                      ? other->start_
                      : other->end_;
    *pRetVal = a - b;
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::ExpandToEnclosingUnit(TextUnit unit) {
    const std::wstring text =
        (owner_ != nullptr) ? owner_->current_text() : std::wstring{};
    const int length = static_cast<int>(text.size());
    if (unit == TextUnit_Document) {
        start_ = 0;
        end_ = length;
        return S_OK;
    }
    if (unit == TextUnit_Character) {
        start_ = clamp_index(start_, length);
        end_ = clamp_index(start_ + 1, length);
        return S_OK;
    }
    // Word / Line / Paragraph: expand to the surrounding whitespace-delimited
    // run. This is a reasonable approximation for a read-only reading surface.
    int begin = clamp_index(start_, length);
    while (begin > 0 && !std::iswspace(text[static_cast<std::size_t>(begin - 1)])) {
        --begin;
    }
    int stop = begin;
    while (stop < length && !std::iswspace(text[static_cast<std::size_t>(stop)])) {
        ++stop;
    }
    start_ = begin;
    end_ = stop;
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::FindAttribute(TEXTATTRIBUTEID /*attributeId*/,
                                           VARIANT /*val*/, BOOL /*backward*/,
                                           ITextRangeProvider** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = nullptr;
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::FindText(BSTR text, BOOL backward,
                                      BOOL ignoreCase,
                                      ITextRangeProvider** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = nullptr;
    if (text == nullptr || owner_ == nullptr) {
        return S_OK;
    }
    std::wstring haystack = owner_->current_text();
    std::wstring needle(text, SysStringLen(text));
    if (needle.empty()) {
        return S_OK;
    }
    const int length = static_cast<int>(haystack.size());
    int from = clamp_index(start_, length);
    int to = clamp_index(end_, length);
    std::wstring scope = haystack.substr(static_cast<std::size_t>(from),
                                         static_cast<std::size_t>(to - from));
    if (ignoreCase) {
        auto lower = [](std::wstring& value) {
            std::transform(value.begin(), value.end(), value.begin(),
                           [](wchar_t ch) {
                               return static_cast<wchar_t>(
                                   std::towlower(ch));
                           });
        };
        lower(scope);
        lower(needle);
    }
    const std::size_t found =
        backward ? scope.rfind(needle) : scope.find(needle);
    if (found == std::wstring::npos) {
        return S_OK;
    }
    const int matchStart = from + static_cast<int>(found);
    const int matchEnd = matchStart + static_cast<int>(needle.size());
    *pRetVal = new (std::nothrow) UiaTextRange(owner_, matchStart, matchEnd);
    return (*pRetVal != nullptr) ? S_OK : E_OUTOFMEMORY;
}

IFACEMETHODIMP UiaTextRange::GetAttributeValue(TEXTATTRIBUTEID attributeId,
                                               VARIANT* pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    VariantInit(pRetVal);
    if (attributeId == UIA_IsReadOnlyAttributeId) {
        pRetVal->vt = VT_BOOL;
        pRetVal->boolVal = VARIANT_TRUE;
        return S_OK;
    }
    // Signal "mixed/unsupported" per UIA contract via the not-supported value.
    IUnknown* notSupported = nullptr;
    const HRESULT hr = UiaGetReservedNotSupportedValue(&notSupported);
    if (SUCCEEDED(hr)) {
        pRetVal->vt = VT_UNKNOWN;
        pRetVal->punkVal = notSupported;
    }
    return hr;
}

IFACEMETHODIMP UiaTextRange::GetBoundingRectangles(SAFEARRAY** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    // Per-glyph geometry is not exposed; return an empty rectangle list.
    *pRetVal = SafeArrayCreateVector(VT_R8, 0, 0);
    return (*pRetVal != nullptr) ? S_OK : E_OUTOFMEMORY;
}

IFACEMETHODIMP UiaTextRange::GetEnclosingElement(
    IRawElementProviderSimple** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = nullptr;
    if (owner_ == nullptr) {
        return S_OK;
    }
    *pRetVal = static_cast<IRawElementProviderSimple*>(owner_);
    owner_->AddRef();
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::GetText(int maxLength, BSTR* pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = nullptr;
    const std::wstring text =
        (owner_ != nullptr) ? owner_->current_text() : std::wstring{};
    const int length = static_cast<int>(text.size());
    const int from = clamp_index(start_, length);
    int to = clamp_index(end_, length);
    int count = to - from;
    if (maxLength >= 0 && count > maxLength) {
        count = maxLength;
    }
    const std::wstring slice =
        text.substr(static_cast<std::size_t>(from),
                    static_cast<std::size_t>(count));
    *pRetVal = SysAllocStringLen(slice.c_str(),
                                 static_cast<UINT>(slice.size()));
    return (*pRetVal != nullptr || slice.empty()) ? S_OK : E_OUTOFMEMORY;
}

IFACEMETHODIMP UiaTextRange::Move(TextUnit unit, int count, int* pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = 0;
    const std::wstring text =
        (owner_ != nullptr) ? owner_->current_text() : std::wstring{};
    const int length = static_cast<int>(text.size());
    if (unit == TextUnit_Character) {
        const int newStart = clamp_index(start_ + count, length);
        *pRetVal = newStart - start_;
        start_ = newStart;
        end_ = clamp_index(start_ + 1, length);
    } else {
        // Coarser units collapse to the document for this read-only surface.
        start_ = 0;
        end_ = length;
    }
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::MoveEndpointByUnit(
    TextPatternRangeEndpoint endpoint, TextUnit unit, int count,
    int* pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = 0;
    const std::wstring text =
        (owner_ != nullptr) ? owner_->current_text() : std::wstring{};
    const int length = static_cast<int>(text.size());
    const int delta = (unit == TextUnit_Character) ? count
                      : (count > 0)                ? length
                                                   : -length;
    if (endpoint == TextPatternRangeEndpoint_Start) {
        const int next = clamp_index(start_ + delta, length);
        *pRetVal = next - start_;
        start_ = next;
        if (end_ < start_) {
            end_ = start_;
        }
    } else {
        const int next = clamp_index(end_ + delta, length);
        *pRetVal = next - end_;
        end_ = next;
        if (start_ > end_) {
            start_ = end_;
        }
    }
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::MoveEndpointByRange(
    TextPatternRangeEndpoint endpoint, ITextRangeProvider* targetRange,
    TextPatternRangeEndpoint targetEndpoint) {
    auto* other = try_unwrap_range(targetRange);
    if (other == nullptr) {
        return E_INVALIDARG;
    }
    const int value = (targetEndpoint == TextPatternRangeEndpoint_Start)
                          ? other->start_
                          : other->end_;
    if (endpoint == TextPatternRangeEndpoint_Start) {
        start_ = value;
        if (end_ < start_) {
            end_ = start_;
        }
    } else {
        end_ = value;
        if (start_ > end_) {
            start_ = end_;
        }
    }
    clamp_to_text();
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::Select() {
    // Read-only surface: selection is a no-op but must succeed per the pattern.
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::AddToSelection() {
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::RemoveFromSelection() {
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::ScrollIntoView(BOOL /*alignToTop*/) {
    return S_OK;
}

IFACEMETHODIMP UiaTextRange::GetChildren(SAFEARRAY** pRetVal) {
    if (pRetVal == nullptr) {
        return E_POINTER;
    }
    *pRetVal = SafeArrayCreateVector(VT_UNKNOWN, 0, 0);
    return (*pRetVal != nullptr) ? S_OK : E_OUTOFMEMORY;
}

}  // namespace dyslexia_reader::windows
