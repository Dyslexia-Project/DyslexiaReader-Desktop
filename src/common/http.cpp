#include "dyslexia_reader/common/http.hpp"

#include "dyslexia_reader/domain.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace dyslexia_reader::common {
namespace {

struct CurlHandle {
    CURL* value = curl_easy_init();
    ~CurlHandle() {
        if (value != nullptr) {
            curl_easy_cleanup(value);
        }
    }
};

struct HeaderList {
    curl_slist* value = nullptr;
    ~HeaderList() { curl_slist_free_all(value); }
    void append(const std::string& header) {
        auto* next = curl_slist_append(value, header.c_str());
        if (next == nullptr) {
            throw ReaderError(ReaderErrorCode::NetworkFailed,
                              "Could not allocate HTTP request headers");
        }
        value = next;
    }
};

struct ResponseBuffer {
    std::string body;
    std::size_t maximum = 0;
    bool exceeded = false;
};

void ensure_option(CURLcode result) {
    if (result != CURLE_OK) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          std::string("Could not configure HTTP request: ") +
                              curl_easy_strerror(result));
    }
}

std::size_t receive_body(char* data, std::size_t size, std::size_t count,
                         void* opaque) {
    auto& output = *static_cast<ResponseBuffer*>(opaque);
    if (size != 0 && count > static_cast<std::size_t>(-1) / size) {
        output.exceeded = true;
        return 0;
    }
    const std::size_t bytes = size * count;
    if (bytes > output.maximum - output.body.size()) {
        output.exceeded = true;
        return 0;
    }
    output.body.append(data, bytes);
    return bytes;
}

std::string lower_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) {
                       return static_cast<char>(std::tolower(ch));
                   });
    return value;
}

std::size_t receive_header(char* data, std::size_t size, std::size_t count,
                           void* opaque) {
    if (size != 0 && count > static_cast<std::size_t>(-1) / size) {
        return 0;
    }
    const std::size_t bytes = size * count;
    const std::string_view line(data, bytes);
    const auto separator = line.find(':');
    if (separator != std::string_view::npos) {
        auto& headers = *static_cast<std::map<std::string, std::string>*>(opaque);
        std::string key = lower_ascii(std::string(line.substr(0, separator)));
        std::size_t start = separator + 1;
        while (start < line.size() &&
               std::isspace(static_cast<unsigned char>(line[start])) != 0) {
            ++start;
        }
        std::size_t end = line.size();
        while (end > start &&
               std::isspace(static_cast<unsigned char>(line[end - 1])) != 0) {
            --end;
        }
        headers[std::move(key)] = std::string(line.substr(start, end - start));
    }
    return bytes;
}

void ensure_curl_initialized() {
    static std::once_flag initialized;
    static CURLcode result = CURLE_FAILED_INIT;
    std::call_once(initialized, [] { result = curl_global_init(CURL_GLOBAL_DEFAULT); });
    if (result != CURLE_OK) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "libcurl global initialization failed");
    }
}

}  // namespace

HttpResponse CurlHttpTransport::send(const HttpRequest& request) {
    ensure_curl_initialized();
    if (request.url.empty() || request.method.empty() ||
        request.timeoutMilliseconds <= 0 || request.maxResponseBytes == 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "HTTP request has invalid URL, method, or limits");
    }
    if (request.method != "GET" && request.method != "POST" &&
        request.method != "PUT" && request.method != "PATCH" &&
        request.method != "DELETE") {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "HTTP method is not supported");
    }
    CurlHandle curl;
    if (curl.value == nullptr) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not create libcurl request handle");
    }
    HeaderList headers;
    for (const auto& header : request.headers) {
        if (header.first.find_first_of("\r\n:") != std::string::npos ||
            header.second.find_first_of("\r\n") != std::string::npos) {
            throw ReaderError(ReaderErrorCode::NetworkFailed,
                              "HTTP request contains an invalid header");
        }
        headers.append(header.first + ": " + header.second);
    }

    ResponseBuffer response{{}, request.maxResponseBytes, false};
    HttpResponse result;
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_URL, request.url.c_str()));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_CUSTOMREQUEST,
                                   request.method.c_str()));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_HTTPHEADER, headers.value));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_WRITEFUNCTION, receive_body));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_WRITEDATA, &response));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_HEADERFUNCTION,
                                   receive_header));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_HEADERDATA,
                                   &result.headers));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_TIMEOUT_MS,
                                   request.timeoutMilliseconds));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_CONNECTTIMEOUT_MS,
                                   std::min(request.timeoutMilliseconds, 5000L)));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_FOLLOWLOCATION, 0L));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_NOSIGNAL, 1L));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_SSL_VERIFYPEER, 1L));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_SSL_VERIFYHOST, 2L));
#if LIBCURL_VERSION_NUM >= 0x075500
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_PROTOCOLS_STR,
                                   "http,https"));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_REDIR_PROTOCOLS_STR,
                                   "https"));
#else
    ensure_option(curl_easy_setopt(
        curl.value, CURLOPT_PROTOCOLS,
        static_cast<long>(CURLPROTO_HTTP | CURLPROTO_HTTPS)));
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_REDIR_PROTOCOLS,
                                   static_cast<long>(CURLPROTO_HTTPS)));
#endif
    ensure_option(curl_easy_setopt(curl.value, CURLOPT_USERAGENT,
                                   "DyslexiaReader-Desktop/1"));
    if (request.method == "POST" || request.method == "PUT" ||
        request.method == "PATCH") {
        ensure_option(curl_easy_setopt(curl.value, CURLOPT_POSTFIELDS,
                                       request.body.data()));
        ensure_option(curl_easy_setopt(
            curl.value, CURLOPT_POSTFIELDSIZE_LARGE,
            static_cast<curl_off_t>(request.body.size())));
    }

    const CURLcode performed = curl_easy_perform(curl.value);
    if (performed != CURLE_OK) {
        const std::string message = response.exceeded
                                        ? "HTTP response exceeded configured size limit"
                                        : std::string("HTTP transport failed: ") +
                                              curl_easy_strerror(performed);
        throw ReaderError(ReaderErrorCode::NetworkFailed, message);
    }
    curl_easy_getinfo(curl.value, CURLINFO_RESPONSE_CODE, &result.statusCode);
    result.body = std::move(response.body);
    return result;
}

void FakeHttpTransport::enqueue_response(HttpResponse response) {
    std::lock_guard<std::mutex> lock(mutex_);
    responses_.push_back(std::move(response));
}

HttpResponse FakeHttpTransport::send(const HttpRequest& request) {
    std::lock_guard<std::mutex> lock(mutex_);
    requests_.push_back(request);
    if (responses_.empty()) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Fake HTTP transport has no queued response");
    }
    HttpResponse response = std::move(responses_.front());
    responses_.erase(responses_.begin());
    return response;
}

std::vector<HttpRequest> FakeHttpTransport::requests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_;
}

}  // namespace dyslexia_reader::common
