#include "dyslexia_reader/windows/document_import_client.hpp"

#include "dyslexia_reader/paragraph_rebuilder.hpp"
#include "dyslexia_reader/windows/platform_profile_client.hpp"

#include <bcrypt.h>
#include <objbase.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <winhttp.h>
#include <wrl/client.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace dyslexia_reader::windows {
namespace {

using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

constexpr std::size_t kMaxUploadBytes = 15U * 1024U * 1024U;
constexpr std::size_t kMaxResponseBytes = 16U * 1024U * 1024U;
constexpr int kHttpTimeoutMs = 60000;

struct WinHttpHandle {
    HINTERNET handle = nullptr;
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET h) noexcept : handle(h) {}
    ~WinHttpHandle() {
        if (handle != nullptr) {
            WinHttpCloseHandle(handle);
        }
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
};

std::wstring lower_ext(const std::filesystem::path& path) {
    std::wstring ext = path.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    return ext;
}

std::wstring utf8_to_wide(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int len = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                        wide.data(), len);
    return wide;
}

std::string wide_to_utf8(const std::wstring& wide) {
    if (wide.empty()) {
        return {};
    }
    const int len = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
        nullptr, nullptr);
    if (len <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                        out.data(), len, nullptr, nullptr);
    return out;
}

std::string sha256_hex(const void* data, std::size_t size) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        return {};
    }
    unsigned char digest[32]{};
    const NTSTATUS st = BCryptHash(
        alg, nullptr, 0,
        static_cast<PUCHAR>(const_cast<void*>(data)),
        static_cast<ULONG>(size),
        digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(alg, 0);
    if (st < 0) {
        return {};
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (unsigned char b : digest) {
        hex.push_back(kHex[(b >> 4) & 0x0F]);
        hex.push_back(kHex[b & 0x0F]);
    }
    return hex;
}

bool is_loopback_host(const std::wstring& host) {
    return _wcsicmp(host.c_str(), L"localhost") == 0 ||
           host == L"127.0.0.1" || host == L"::1" || host == L"[::1]";
}

WordCorrectionKind parse_correction_kind(const std::string& value) {
    if (value == "MIRROR_REVERSAL") return WordCorrectionKind::MirrorReversal;
    if (value == "TRANSPOSITION") return WordCorrectionKind::Transposition;
    if (value == "PHONETIC_SPELLING") return WordCorrectionKind::PhoneticSpelling;
    if (value == "DIACRITIC_RESTORATION") return WordCorrectionKind::DiacriticRestoration;
    if (value == "LOW_CONFIDENCE") return WordCorrectionKind::LowConfidence;
    return WordCorrectionKind::None;
}

std::string sanitize_filename(std::string name) {
    for (char& ch : name) {
        if (ch == '"' || ch == '\r' || ch == '\n' || ch == '\\' || ch == '/') {
            ch = '_';
        }
    }
    return name.empty() ? "upload.bin" : name;
}

std::vector<ReconstructedWord> slice_spans_for_page(
    const std::vector<ReconstructedWord>& allSpans,
    TextOffset pageStart,
    TextOffset pageLength) {
    std::vector<ReconstructedWord> out;
    const TextOffset pageEnd = pageStart + pageLength;
    for (const auto& span : allSpans) {
        if (span.text.start >= pageStart &&
            span.text.start + span.text.length <= pageEnd) {
            ReconstructedWord local = span;
            local.text.start -= pageStart;
            out.push_back(std::move(local));
        }
    }
    return out;
}

}  // namespace

WindowsDocumentImportClient::WindowsDocumentImportClient(
    std::wstring platformBaseUrl)
    : baseUrl_(platformBaseUrl.empty()
                   ? WindowsPlatformProfileClient::default_platform_base_url()
                   : std::move(platformBaseUrl)) {}

bool WindowsDocumentImportClient::is_supported_extension(
    const std::filesystem::path& path) {
    const std::wstring ext = lower_ext(path);
    return ext == L".txt" || ext == L".pdf" || ext == L".docx" ||
           ext == L".png" || ext == L".jpg" || ext == L".jpeg" ||
           ext == L".webp";
}

bool WindowsDocumentImportClient::is_image_extension(
    const std::filesystem::path& path) {
    const std::wstring ext = lower_ext(path);
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg" ||
           ext == L".webp";
}

std::string WindowsDocumentImportClient::mime_type_for_extension(
    const std::filesystem::path& path) {
    const std::wstring ext = lower_ext(path);
    if (ext == L".pdf") return "application/pdf";
    if (ext == L".docx") {
        return "application/vnd.openxmlformats-officedocument.wordprocessingml.document";
    }
    if (ext == L".txt") return "text/plain";
    if (ext == L".png") return "image/png";
    if (ext == L".jpg" || ext == L".jpeg") return "image/jpeg";
    if (ext == L".webp") return "image/webp";
    return "application/octet-stream";
}

struct ComScope {
    bool shouldUninit = false;
    explicit ComScope(DWORD coinit) {
        shouldUninit = SUCCEEDED(CoInitializeEx(nullptr, coinit));
    }
    ~ComScope() {
        if (shouldUninit) {
            CoUninitialize();
        }
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
};

std::optional<std::filesystem::path>
WindowsDocumentImportClient::open_file_dialog(HWND owner) {
    ComScope comScope(COINIT_APARTMENTTHREADED);

    ComPtr<IFileOpenDialog> dialog;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                                  CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
    if (FAILED(hr) || !dialog) {
        return std::nullopt;
    }

    static constexpr COMDLG_FILTERSPEC kFilters[] = {
        {L"Supported Documents & Images", L"*.txt;*.pdf;*.docx;*.png;*.jpg;*.jpeg;*.webp"},
        {L"Plain Text (*.txt)", L"*.txt"},
        {L"Documents (*.pdf;*.docx)", L"*.pdf;*.docx"},
        {L"Images & Handwriting (*.png;*.jpg;*.jpeg;*.webp)", L"*.png;*.jpg;*.jpeg;*.webp"},
    };
    dialog->SetFileTypes(static_cast<UINT>(std::size(kFilters)), kFilters);
    dialog->SetTitle(L"Open Document or Handwriting Photo");

    std::optional<std::filesystem::path> result;
    if (SUCCEEDED(dialog->Show(owner))) {
        ComPtr<IShellItem> item;
        if (SUCCEEDED(dialog->GetResult(&item)) && item) {
            PWSTR rawPath = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &rawPath)) &&
                rawPath != nullptr) {
                result = std::filesystem::path(rawPath);
                CoTaskMemFree(rawPath);
            }
        }
    }
    return result;
}

ReadingDocument WindowsDocumentImportClient::load_text_file_offline(
    const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        throw ReaderError(ReaderErrorCode::OcrFailed,
                          "Could not open local text file");
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    std::string raw = buffer.str();
    if (raw.size() > kMaxUploadBytes) {
        throw ReaderError(ReaderErrorCode::OcrFailed,
                          "Text file exceeds 15 MiB limit");
    }

    std::u16string text;
    if (raw.size() >= 2 && static_cast<unsigned char>(raw[0]) == 0xFF &&
        static_cast<unsigned char>(raw[1]) == 0xFE) {
        // UTF-16 LE BOM
        const std::size_t count = (raw.size() - 2) / 2;
        text.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            const auto lo = static_cast<unsigned char>(raw[2 + i * 2]);
            const auto hi = static_cast<unsigned char>(raw[2 + i * 2 + 1]);
            text[i] = static_cast<char16_t>(lo | (hi << 8));
        }
    } else {
        if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
            static_cast<unsigned char>(raw[1]) == 0xBB &&
            static_cast<unsigned char>(raw[2]) == 0xBF) {
            raw.erase(0, 3);
        }
        text = utf8_to_utf16(raw);
    }

    ReadingDocument doc = build_reading_document_from_utf16(text);
    doc.pages = {{1, doc.text, 1.0F, {}}};
    doc.activePageIndex = 0;
    return doc;
}

std::vector<std::uint8_t>
WindowsDocumentImportClient::encode_captured_image_to_png(
    const CapturedImage& image) {
    if (image.width == 0 || image.height == 0 || image.pixels.empty()) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Captured image buffer is empty");
    }
    ComScope comScope(COINIT_MULTITHREADED);

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                  CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Failed to initialize Windows Imaging Component");
    }

    ComPtr<IStream> stream;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (FAILED(hr) || !stream) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Failed to allocate PNG memory stream");
    }

    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr) || !encoder ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Failed to initialize PNG encoder");
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr) || !frame || FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(image.width, image.height))) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Failed to configure PNG frame");
    }

    WICPixelFormatGUID pixelFormat =
        (image.pixelFormat == PixelFormat::Rgba8)
            ? GUID_WICPixelFormat32bppRGBA
            : GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&pixelFormat))) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Failed to set PNG pixel format");
    }

    const UINT stride = image.strideBytes != 0 ? image.strideBytes
                                               : image.width * 4U;
    hr = frame->WritePixels(
        image.height, stride,
        static_cast<UINT>(image.pixels.size()),
        const_cast<BYTE*>(image.pixels.data()));
    if (FAILED(hr) || FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Failed to encode PNG pixels");
    }

    HGLOBAL hGlobal = nullptr;
    hr = GetHGlobalFromStream(stream.Get(), &hGlobal);
    if (FAILED(hr) || hGlobal == nullptr) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Failed to extract encoded PNG bytes");
    }
    const SIZE_T byteCount = GlobalSize(hGlobal);
    const void* locked = GlobalLock(hGlobal);
    std::vector<std::uint8_t> png;
    if (locked != nullptr && byteCount > 0) {
        const auto* ptr = static_cast<const std::uint8_t*>(locked);
        png.assign(ptr, ptr + byteCount);
        GlobalUnlock(hGlobal);
    }
    if (png.empty()) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Encoded PNG buffer was empty");
    }
    return png;
}

ReadingDocument
WindowsDocumentImportClient::parse_document_extract_response_json(
    const std::string& jsonText) {
    Json root;
    try {
        root = Json::parse(jsonText);
    } catch (const Json::exception& ex) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          std::string("Invalid document extraction JSON: ") +
                              ex.what());
    }
    if (!root.is_object()) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Document extraction response must be a JSON object");
    }

    const std::string reconstructedUtf8 = root.value("reconstructedText", "");
    const std::u16string fullText = utf8_to_utf16(reconstructedUtf8);

    std::vector<ReconstructedWord> allSpans;
    if (root.contains("wordSpans") && root["wordSpans"].is_array()) {
        for (const auto& item : root["wordSpans"]) {
            if (!item.is_object()) continue;
            const int startIdx = item.value("start", -1);
            const int endIdx = item.value("end", -1);
            if (startIdx < 0 || endIdx <= startIdx) continue;

            // Platform Spring Boot Java offsets are UTF-16 code-unit indices in reconstructedText.
            const auto start = static_cast<TextOffset>(startIdx);
            const auto end = static_cast<TextOffset>(endIdx);
            if (end > fullText.size()) continue;

            ReconstructedWord word;
            word.text = {start, end - start};
            word.literalText = utf8_to_utf16(item.value("literalText", ""));
            word.reconstructedText =
                utf8_to_utf16(item.value("reconstructedText", ""));
            word.confidence = item.value("confidence", 1.0F);
            word.correctionKind =
                parse_correction_kind(item.value("correctionKind", "NONE"));
            word.showingLiteral = false;
            allSpans.push_back(std::move(word));
        }
    }

    std::vector<DocumentPage> pages;
    if (root.contains("pages") && root["pages"].is_array()) {
        TextOffset runningOffset = 0;
        for (const auto& p : root["pages"]) {
            if (!p.is_object()) continue;
            DocumentPage page;
            page.pageNumber = static_cast<std::uint32_t>(
                std::max(1, p.value("pageNumber", static_cast<int>(pages.size() + 1))));
            page.text = utf8_to_utf16(p.value("text", ""));
            page.confidence = p.value("confidence", 1.0F);
            page.reconstructedWords = slice_spans_for_page(
                allSpans, runningOffset, static_cast<TextOffset>(page.text.size()));
            runningOffset += static_cast<TextOffset>(page.text.size()) + 2U;  // "\n\n"
            pages.push_back(std::move(page));
        }
    }

    if (pages.empty()) {
        pages.push_back({1, fullText, root.value("overallConfidence", 1.0F), allSpans});
    }

    ReadingDocument doc = build_reading_document_from_utf16(pages.front().text);
    doc.reconstructedWords = pages.front().reconstructedWords;
    doc.pages = std::move(pages);
    doc.activePageIndex = 0;
    return doc;
}

void WindowsDocumentImportClient::append_document_pages(
    ReadingDocument& target,
    const ReadingDocument& incoming) {
    if (target.pages.empty()) {
        target.pages.push_back({1, target.text, 1.0F, target.reconstructedWords});
        target.activePageIndex = 0;
    }

    const std::size_t firstNewIndex = target.pages.size();
    if (!incoming.pages.empty()) {
        for (const auto& p : incoming.pages) {
            DocumentPage copy = p;
            copy.pageNumber = static_cast<std::uint32_t>(target.pages.size() + 1);
            target.pages.push_back(std::move(copy));
        }
    } else if (!incoming.text.empty()) {
        target.pages.push_back({static_cast<std::uint32_t>(target.pages.size() + 1),
                                incoming.text, 1.0F, incoming.reconstructedWords});
    }

    if (firstNewIndex < target.pages.size()) {
        target.activePageIndex = firstNewIndex;
        const auto& activePage = target.pages[target.activePageIndex];
        ReadingDocument rebuilt = build_reading_document_from_utf16(activePage.text);
        target.text = std::move(rebuilt.text);
        target.paragraphs = std::move(rebuilt.paragraphs);
        target.sentences = std::move(rebuilt.sentences);
        target.words = std::move(rebuilt.words);
        target.reconstructedWords = activePage.reconstructedWords;
    }
}

ReadingDocument WindowsDocumentImportClient::extract_file_remote(
    const std::filesystem::path& filePath,
    const std::string& languageTag,
    const std::string& imageType,
    const std::string& bearerToken) const {
    std::ifstream in(filePath, std::ios::binary);
    if (!in.is_open()) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not open selected file for extraction");
    }
    in.seekg(0, std::ios::end);
    const auto sz = in.tellg();
    if (sz <= 0 || static_cast<std::size_t>(sz) > kMaxUploadBytes) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "File must be non-empty and at most 15 MiB");
    }
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
    in.read(reinterpret_cast<char*>(bytes.data()), sz);

    const std::string fileName = wide_to_utf8(filePath.filename().wstring());
    const std::string mimeType = mime_type_for_extension(filePath);
    const std::string model =
        (imageType == "PRINTED_IMAGE") ? "ppocrv6" : "trocr";
    return extract_bytes_remote(fileName, mimeType, bytes, languageTag, model,
                                imageType, bearerToken);
}

ReadingDocument WindowsDocumentImportClient::extract_bytes_remote(
    const std::string& fileName,
    const std::string& mimeType,
    const std::vector<std::uint8_t>& bytes,
    const std::string& languageTag,
    const std::string& model,
    const std::string& imageType,
    const std::string& bearerToken) const {
    if (bytes.empty() || bytes.size() > kMaxUploadBytes) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Upload payload must be non-empty and <= 15 MiB");
    }

    const std::size_t bufLen = baseUrl_.size() + 1;
    std::wstring scheme(bufLen, L'\0');
    std::wstring host(bufLen, L'\0');
    std::wstring urlPath(bufLen, L'\0');
    URL_COMPONENTSW components{};
    components.dwStructSize = sizeof(components);
    components.lpszScheme = scheme.data();
    components.dwSchemeLength = static_cast<DWORD>(scheme.size());
    components.lpszHostName = host.data();
    components.dwHostNameLength = static_cast<DWORD>(host.size());
    components.lpszUrlPath = urlPath.data();
    components.dwUrlPathLength = static_cast<DWORD>(urlPath.size());

    if (!WinHttpCrackUrl(baseUrl_.c_str(), static_cast<DWORD>(baseUrl_.size()),
                         0, &components)) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Invalid Platform base URL");
    }
    scheme.resize(components.dwSchemeLength);
    host.resize(components.dwHostNameLength);
    urlPath.resize(components.dwUrlPathLength);
    const bool useTls = (_wcsicmp(scheme.c_str(), L"https") == 0);
    if (!useTls && !(_wcsicmp(scheme.c_str(), L"http") == 0 &&
                     is_loopback_host(host))) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Platform URL must use HTTPS (except localhost)");
    }
    while (!urlPath.empty() && urlPath.back() == L'/') {
        urlPath.pop_back();
    }

    const std::string safeLang =
        (languageTag == "en-GB" || languageTag == "ro-RO" ||
         languageTag == "bilingual-en-ro")
            ? languageTag
            : "en-US";
    const std::string safeModel =
        (model == "crnn" || model == "ppocrv6") ? model : "trocr";
    const std::string safeImageType =
        (imageType == "PRINTED_IMAGE") ? "PRINTED_IMAGE" : "HANDWRITTEN_IMAGE";

    const std::wstring fullPath =
        urlPath + L"/api/v1/documents/extract?language=" +
        utf8_to_wide(safeLang) + L"&model=" + utf8_to_wide(safeModel) +
        L"&imageType=" + utf8_to_wide(safeImageType);

    const std::string boundary = "----DyslexiaReaderBoundary9f3a7b2c";
    const std::string safeFile = sanitize_filename(fileName);
    std::string body;
    body.reserve(bytes.size() + 512);
    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"file\"; filename=\"" +
            safeFile + "\"\r\n";
    body += "Content-Type: " + mimeType + "\r\n\r\n";
    body.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    body += "\r\n--" + boundary + "--\r\n";

    WinHttpHandle session(WinHttpOpen(L"DyslexiaReader-Desktop/1.0",
                                      WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME,
                                      WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.handle) {
        throw ReaderError(ReaderErrorCode::NetworkFailed, "WinHttpOpen failed");
    }
    WinHttpSetTimeouts(session.handle, 10000, 10000, kHttpTimeoutMs,
                       kHttpTimeoutMs);

    WinHttpHandle connection(
        WinHttpConnect(session.handle, host.c_str(), components.nPort, 0));
    if (!connection.handle) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not connect to Platform extraction service");
    }

    WinHttpHandle req(WinHttpOpenRequest(
        connection.handle, L"POST", fullPath.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        useTls ? WINHTTP_FLAG_SECURE : 0));
    if (!req.handle) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "WinHttpOpenRequest failed");
    }

    const std::string idemHash = sha256_hex(bytes.data(), bytes.size());
    std::wstring headers =
        L"Accept: application/json\r\nContent-Type: multipart/form-data; boundary=" +
        utf8_to_wide(boundary) + L"\r\n";
    if (!idemHash.empty()) {
        headers += L"Idempotency-Key: doc-" + utf8_to_wide(idemHash.substr(0, 32)) +
                   L"\r\n";
    }
    if (!bearerToken.empty()) {
        headers += L"Authorization: Bearer " + utf8_to_wide(bearerToken) + L"\r\n";
    }

    if (!WinHttpSendRequest(req.handle, headers.c_str(),
                            static_cast<DWORD>(headers.size()),
                            const_cast<char*>(body.data()),
                            static_cast<DWORD>(body.size()),
                            static_cast<DWORD>(body.size()), 0) ||
        !WinHttpReceiveResponse(req.handle, nullptr)) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Failed to upload document to Platform service");
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(req.handle,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
                        WINHTTP_NO_HEADER_INDEX);

    std::string responseBody;
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(req.handle, &available) || available == 0) {
            break;
        }
        if (responseBody.size() + available > kMaxResponseBytes) {
            throw ReaderError(ReaderErrorCode::NetworkFailed,
                              "Extraction response exceeded size limit");
        }
        const std::size_t off = responseBody.size();
        responseBody.resize(off + available);
        DWORD readBytes = 0;
        if (!WinHttpReadData(req.handle, responseBody.data() + off, available,
                             &readBytes)) {
            break;
        }
        responseBody.resize(off + readBytes);
    }

    if (statusCode == 402 || statusCode == 429) {
        throw ReaderError(ReaderErrorCode::QuotaExceededFallback,
                          "Monthly cloud OCR quota or rate limit reached (HTTP " +
                              std::to_string(statusCode) + ")");
    }
    if (statusCode < 200 || statusCode >= 300) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Document extraction failed with HTTP " +
                              std::to_string(statusCode));
    }

    return parse_document_extract_response_json(responseBody);
}

}  // namespace dyslexia_reader::windows
