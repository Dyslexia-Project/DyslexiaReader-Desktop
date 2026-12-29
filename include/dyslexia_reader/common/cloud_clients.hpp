#pragma once

#include "dyslexia_reader/common/http.hpp"
#include "dyslexia_reader/domain.hpp"
#include "dyslexia_reader/interfaces.hpp"

#include <functional>
#include <string>

namespace dyslexia_reader::common {

using BearerTokenProvider = std::function<std::string()>;

enum class SpeechWireFormat { Provisional, PlatformV1 };

class CloudSpeechClient final : public ICloudSpeechClient {
public:
    CloudSpeechClient(IHttpTransport& transport, std::string baseUrl,
                      BearerTokenProvider tokenProvider = {},
                      SpeechWireFormat format = SpeechWireFormat::Provisional);
    CloudSpeechResult synthesize(const CloudSpeechRequest& request) override;

private:
    IHttpTransport& transport_;
    std::string endpoint_;
    BearerTokenProvider tokenProvider_;
    SpeechWireFormat format_;
};

struct SyncedProfileResult {
    ReadingProfile profile;
    std::string etag;
    bool conflict412 = false;
    bool notFound404 = false;
};

class ProfileShareClient final {
public:
    ProfileShareClient(IHttpTransport& transport, std::string baseUrl,
                       BearerTokenProvider tokenProvider = {});
    std::string share_profile(const ReadingProfile& profile);
    ReadingProfile fetch_profile(const std::string& shareCode);
    SyncedProfileResult fetch_authenticated_profile();
    SyncedProfileResult put_authenticated_profile(
        const ReadingProfile& profile, const std::string& ifMatchEtag = {});

    static std::string normalize_share_code(const std::string& rawCode);
    static std::string serialize_profile(const ReadingProfile& profile);
    static ReadingProfile parse_profile(const std::string& jsonText);

private:
    IHttpTransport& transport_;
    std::string baseUrl_;
    BearerTokenProvider tokenProvider_;
};

struct DocumentExtractionRequest {
    std::string fileName;
    std::string mimeType;
    std::string language = "en-US";
    std::vector<std::uint8_t> bytes;
};

struct DocumentExtractionResult {
    struct Page {
        std::uint32_t pageNumber = 0;
        std::string text;
        float confidence = 0.0F;
    };

    std::string sourceType;
    std::string extractionEngine;
    std::string language;
    std::uint32_t pageCount = 0;
    std::string rawText;
    std::string reconstructedText;
    float overallConfidence = 0.0F;
    std::vector<Page> pages;
    std::vector<ReconstructedWord> reconstructedWords;
};

class DocumentExtractionClient final {
public:
    DocumentExtractionClient(IHttpTransport& transport, std::string baseUrl,
                             BearerTokenProvider tokenProvider = {});
    DocumentExtractionResult extract(const DocumentExtractionRequest& request);
    DocumentExtractionResult extract_multipart(
        const DocumentExtractionRequest& request,
        const std::string& model = "trocr",
        const std::string& imageType = "");

private:
    IHttpTransport& transport_;
    std::string endpoint_;
    BearerTokenProvider tokenProvider_;
};

}  // namespace dyslexia_reader::common
