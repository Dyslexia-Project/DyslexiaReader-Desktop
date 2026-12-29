#include "dyslexia_reader/windows/document_import_client.hpp"
#include "dyslexia_reader/windows/pkce_auth_client.hpp"
#include "dyslexia_reader/windows/platform_profile_client.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "CHECK failed: " #cond " at " << __FILE__ << ":"   \
                      << __LINE__ << std::endl;                              \
            std::exit(1);                                                    \
        }                                                                    \
    } while (false)

int main() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::windows;

    // 1. Endpoint validation: HTTPS & loopback HTTP allowed; plain remote HTTP rejected.
    {
        WindowsPlatformProfileClient httpsClient(
            L"https://platform.dyslexia.example.com");
        WindowsPlatformProfileClient localhostClient(L"http://localhost:8080");
        WindowsPlatformProfileClient loopbackIpClient(L"http://127.0.0.1:8080");
        (void)httpsClient;
        (void)localhostClient;
        (void)loopbackIpClient;

        bool rejectedPlainHttp = false;
        try {
            WindowsPlatformProfileClient insecure(
                L"http://platform.dyslexia.example.com");
        } catch (const ReaderError& err) {
            rejectedPlainHttp = (err.code() == ReaderErrorCode::NetworkFailed);
        }
        CHECK(rejectedPlainHttp);
    }

    // 2. Share code normalization & validation.
    {
        CHECK(WindowsPlatformProfileClient::normalize_share_code(
                  " ab12cd34 \n") == "AB12CD34");

        bool rejectedShort = false;
        try {
            (void)WindowsPlatformProfileClient::normalize_share_code("ab1");
        } catch (const ReaderError& err) {
            rejectedShort = (err.code() == ReaderErrorCode::InvalidProfile);
        }
        CHECK(rejectedShort);

        bool rejectedSymbols = false;
        try {
            (void)WindowsPlatformProfileClient::normalize_share_code("ab12/cd");
        } catch (const ReaderError& err) {
            rejectedSymbols = (err.code() == ReaderErrorCode::InvalidProfile);
        }
        CHECK(rejectedSymbols);
    }

    // 3. Round-trip canonical schema v1 profile serialization & parsing.
    {
        ReadingProfile profile;
        profile.schemaVersion = 1;
        profile.fontFamily = FontFamily::AtkinsonHyperlegible;
        profile.fontSizePt = 22.0F;
        profile.letterSpacingEm = 0.08F;
        profile.wordSpacingEm = 0.25F;
        profile.lineHeight = 1.6F;
        profile.lineWidthCh = 64;
        profile.theme = ThemeId::Sepia;
        profile.aids.bionicReading = true;
        profile.aids.readingRuler = false;
        profile.aids.bimodalHighlighting = true;

        const std::string json =
            WindowsPlatformProfileClient::serialize_profile_json(profile);
        CHECK(json.find("\"schemaVersion\":1") != std::string::npos);
        CHECK(json.find("\"fontFamily\":\"Atkinson Hyperlegible\"") !=
              std::string::npos);
        CHECK(json.find("\"theme\":\"sepia\"") != std::string::npos);
        CHECK(json.find("\"bionicReading\":true") != std::string::npos);

        const ReadingProfile parsed =
            WindowsPlatformProfileClient::parse_profile_json(json);
        CHECK(parsed.schemaVersion == 1);
        CHECK(parsed.fontFamily == FontFamily::AtkinsonHyperlegible);
        CHECK(parsed.fontSizePt == 22.0F);
        CHECK(parsed.lineWidthCh == 64);
        CHECK(parsed.theme == ThemeId::Sepia);
        CHECK(parsed.aids.bionicReading);
        CHECK(!parsed.aids.readingRuler);
        CHECK(parsed.aids.bimodalHighlighting);
    }

    // 4. Reject out-of-bounds profiles cleanly.
    {
        const std::string outOfBounds = R"({
            "schemaVersion": 1,
            "fontFamily": "Lexend",
            "fontSizePt": 99,
            "letterSpacingEm": 0.05,
            "wordSpacingEm": 0.16,
            "lineHeight": 1.6,
            "lineWidthCh": 65,
            "theme": "warm-cream",
            "aids": { "bionicReading": false, "readingRuler": true, "bimodalHighlighting": false }
        })";
        bool rejectedBounds = false;
        try {
            (void)WindowsPlatformProfileClient::parse_profile_json(outOfBounds);
        } catch (const ReaderError& err) {
            rejectedBounds = (err.code() == ReaderErrorCode::InvalidProfile);
        }
        CHECK(rejectedBounds);
    }

    // 5. Parse share response code from Platform POST /api/v1/profiles/share.
    {
        CHECK(WindowsPlatformProfileClient::parse_share_response_code(
                  R"({"code":"zx98qp12"})") == "ZX98QP12");
    }

    // 6. Parse document-extract-v1 multi-page + wordSpans response & append_document_pages (#63/#65).
    {
        const std::string extractJson = R"({
            "schemaVersion": 1,
            "sourceType": "HANDWRITTEN_IMAGE",
            "extractionEngine": "trocr-onnx",
            "language": "en-US",
            "pageCount": 2,
            "rawText": "The dird flies.\n\nSecond page text.",
            "reconstructedText": "The bird flies.\n\nSecond page text.",
            "overallConfidence": 0.92,
            "pages": [
                { "pageNumber": 1, "text": "The bird flies.", "confidence": 0.90 },
                { "pageNumber": 2, "text": "Second page text.", "confidence": 0.94 }
            ],
            "wordSpans": [
                { "start": 4, "end": 8, "literalText": "dird", "reconstructedText": "bird",
                  "confidence": 0.91, "correctionKind": "MIRROR_REVERSAL" }
            ]
        })";
        ReadingDocument parsed =
            WindowsDocumentImportClient::parse_document_extract_response_json(extractJson);
        CHECK(parsed.pages.size() == 2);
        CHECK(parsed.activePageIndex == 0);
        CHECK(parsed.text == u"The bird flies.");
        CHECK(parsed.reconstructedWords.size() == 1);
        CHECK(parsed.reconstructedWords[0].literalText == u"dird");
        CHECK(parsed.reconstructedWords[0].reconstructedText == u"bird");
        CHECK(parsed.reconstructedWords[0].correctionKind == WordCorrectionKind::MirrorReversal);

        ReadingDocument extra;
        extra.text = u"Third appended page.";
        WindowsDocumentImportClient::append_document_pages(parsed, extra);
        CHECK(parsed.pages.size() == 3);
        CHECK(parsed.activePageIndex == 2);
        CHECK(parsed.text == u"Third appended page.");

        // WIC PNG encoding smoke test
        CapturedImage img;
        img.width = 4;
        img.height = 4;
        img.strideBytes = 16;
        img.pixelFormat = PixelFormat::Bgra8;
        img.pixels.assign(64, 0xFF);
        const auto png = WindowsDocumentImportClient::encode_captured_image_to_png(img);
        CHECK(png.size() > 8 && png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G');
    }

    // 7. RFC 7636 S256 PKCE test vector + DPAPI Credential Manager round-trip (#63).
    {
        const std::string rfcVerifier = "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk";
        const std::string expectedChallenge = "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM";
        CHECK(WindowsPkceAuthClient::compute_s256_challenge(rfcVerifier) == expectedChallenge);
        CHECK(WindowsPkceAuthClient::generate_code_verifier().size() == 43);

        const std::wstring testTarget = L"DyslexiaReaderDesktop/SmokeTestToken";
        StoredAuthSession sample;
        sample.accessToken = "jwt-test-token-123";
        sample.refreshToken = "refresh-opaque-456";
        sample.expiresAtEpochSec = 1900000000;
        sample.email = "student@example.com";
        sample.displayName = "Student";
        sample.deviceId = "dev-1";
        CHECK(WindowsPkceAuthClient::save_session_dpapi(sample, testTarget));
        const auto loaded = WindowsPkceAuthClient::load_session_dpapi(testTarget);
        CHECK(loaded.has_value());
        CHECK(loaded->accessToken == sample.accessToken);
        CHECK(loaded->refreshToken == sample.refreshToken);
        CHECK(loaded->expiresAtEpochSec == sample.expiresAtEpochSec);
        CHECK(loaded->email == sample.email);
        WindowsPkceAuthClient::clear_session_dpapi(testTarget);
        CHECK(!WindowsPkceAuthClient::load_session_dpapi(testTarget).has_value());
    }

    std::cout << "platform_profile_smoke: ALL CHECKS PASSED\n";
    return 0;
}
