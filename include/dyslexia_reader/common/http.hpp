#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace dyslexia_reader::common {

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::map<std::string, std::string> headers;
    std::string body;
    long timeoutMilliseconds = 10000;
    std::size_t maxResponseBytes = 1024U * 1024U;
};

struct HttpResponse {
    long statusCode = 0;
    std::map<std::string, std::string> headers;
    std::string body;
};

class IHttpTransport {
public:
    virtual ~IHttpTransport() = default;
    virtual HttpResponse send(const HttpRequest& request) = 0;
};

class CurlHttpTransport final : public IHttpTransport {
public:
    HttpResponse send(const HttpRequest& request) override;
};

class FakeHttpTransport final : public IHttpTransport {
public:
    void enqueue_response(HttpResponse response);
    HttpResponse send(const HttpRequest& request) override;
    std::vector<HttpRequest> requests() const;

private:
    mutable std::mutex mutex_;
    std::vector<HttpRequest> requests_;
    std::vector<HttpResponse> responses_;
};

}  // namespace dyslexia_reader::common
