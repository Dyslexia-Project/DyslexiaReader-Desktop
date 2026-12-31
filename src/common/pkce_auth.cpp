#include "dyslexia_reader/common/pkce_auth.hpp"

#include "dyslexia_reader/domain.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace dyslexia_reader::common {
namespace {

using Json = nlohmann::json;

// Pure RFC 6234 SHA-256 implementation (zero external crypto dependencies).
std::array<std::uint8_t, 32> sha256_bytes(std::string_view input) {
    static constexpr std::array<std::uint32_t, 64> kK = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
        0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
        0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
        0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
        0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
        0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
        0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
        0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
        0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
        0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
        0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
        0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
        0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

    auto rotr = [](std::uint32_t x, std::uint32_t n) -> std::uint32_t {
        return (x >> n) | (x << (32U - n));
    };

    std::array<std::uint32_t, 8> h = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U,
                                      0xa54ff53aU, 0x510e527fU, 0x9b05688cU,
                                      0x1f83d9abU, 0x5be0cd19U};

    const std::uint64_t bitLen = static_cast<std::uint64_t>(input.size()) * 8ULL;
    std::vector<std::uint8_t> msg(input.begin(), input.end());
    msg.push_back(0x80U);
    while ((msg.size() % 64U) != 56U) {
        msg.push_back(0x00U);
    }
    for (int shift = 56; shift >= 0; shift -= 8) {
        msg.push_back(static_cast<std::uint8_t>((bitLen >> shift) & 0xFFU));
    }

    for (std::size_t chunk = 0; chunk < msg.size(); chunk += 64U) {
        std::array<std::uint32_t, 64> w{};
        for (std::size_t i = 0; i < 16U; ++i) {
            const std::size_t off = chunk + i * 4U;
            w[i] = (static_cast<std::uint32_t>(msg[off]) << 24U) |
                   (static_cast<std::uint32_t>(msg[off + 1U]) << 16U) |
                   (static_cast<std::uint32_t>(msg[off + 2U]) << 8U) |
                   static_cast<std::uint32_t>(msg[off + 3U]);
        }
        for (std::size_t i = 16U; i < 64U; ++i) {
            const std::uint32_t s0 =
                rotr(w[i - 15U], 7U) ^ rotr(w[i - 15U], 18U) ^ (w[i - 15U] >> 3U);
            const std::uint32_t s1 =
                rotr(w[i - 2U], 17U) ^ rotr(w[i - 2U], 19U) ^ (w[i - 2U] >> 10U);
            w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
        }

        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        std::uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (std::size_t i = 0; i < 64U; ++i) {
            const std::uint32_t s1 = rotr(e, 6U) ^ rotr(e, 11U) ^ rotr(e, 25U);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t temp1 = hh + s1 + ch + kK[i] + w[i];
            const std::uint32_t s0 = rotr(a, 2U) ^ rotr(a, 13U) ^ rotr(a, 22U);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = s0 + maj;

            hh = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    std::array<std::uint8_t, 32> digest{};
    for (std::size_t i = 0; i < 8U; ++i) {
        digest[i * 4U] = static_cast<std::uint8_t>((h[i] >> 24U) & 0xFFU);
        digest[i * 4U + 1U] = static_cast<std::uint8_t>((h[i] >> 16U) & 0xFFU);
        digest[i * 4U + 2U] = static_cast<std::uint8_t>((h[i] >> 8U) & 0xFFU);
        digest[i * 4U + 3U] = static_cast<std::uint8_t>(h[i] & 0xFFU);
    }
    return digest;
}

std::string base64url_no_pad(const std::uint8_t* data, std::size_t len) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((len + 2U) / 3U) * 4U);
    for (std::size_t i = 0; i < len; i += 3U) {
        const std::uint32_t b0 = data[i];
        const std::uint32_t b1 = (i + 1U < len) ? data[i + 1U] : 0U;
        const std::uint32_t b2 = (i + 2U < len) ? data[i + 2U] : 0U;
        const std::uint32_t n = (b0 << 16U) | (b1 << 8U) | b2;
        out.push_back(kTable[(n >> 18U) & 0x3FU]);
        out.push_back(kTable[(n >> 12U) & 0x3FU]);
        if (i + 1U < len) out.push_back(kTable[(n >> 6U) & 0x3FU]);
        if (i + 2U < len) out.push_back(kTable[n & 0x3FU]);
    }
    return out;
}

std::string trim_trailing_slash(std::string url) {
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    return url;
}

std::int64_t current_epoch_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

#if !defined(_WIN32)
bool constant_time_equals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

std::string url_decode(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    auto hexVal = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2U < input.size()) {
            const int hi = hexVal(input[i + 1U]);
            const int lo = hexVal(input[i + 2U]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2U;
                continue;
            }
        } else if (input[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(input[i]);
    }
    return out;
}

std::string query_param(std::string_view query, std::string_view key) {
    std::size_t pos = 0;
    while (pos < query.size()) {
        std::size_t amp = query.find('&', pos);
        if (amp == std::string_view::npos) amp = query.size();
        const std::string_view pair = query.substr(pos, amp - pos);
        const std::size_t eq = pair.find('=');
        if (eq != std::string_view::npos && pair.substr(0, eq) == key) {
            return url_decode(pair.substr(eq + 1U));
        }
        pos = amp + 1U;
    }
    return {};
}
#endif

}  // namespace

std::string sha256_hex(std::string_view input) {
    static constexpr char kHex[] = "0123456789abcdef";
    const auto digest = sha256_bytes(input);
    std::string hex;
    hex.reserve(64);
    for (const std::uint8_t byte : digest) {
        hex.push_back(kHex[(byte >> 4U) & 0x0FU]);
        hex.push_back(kHex[byte & 0x0FU]);
    }
    return hex;
}

std::string compute_pkce_s256_challenge(std::string_view codeVerifier) {
    const auto digest = sha256_bytes(codeVerifier);
    return base64url_no_pad(digest.data(), digest.size());
}

std::string generate_random_base64url(std::size_t byteCount) {
    std::random_device rd;
    std::vector<std::uint8_t> bytes(byteCount);
    for (std::size_t i = 0; i < byteCount; ++i) {
        bytes[i] = static_cast<std::uint8_t>(rd() & 0xFFU);
    }
    return base64url_no_pad(bytes.data(), bytes.size());
}

std::string url_encode_component(std::string_view input) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(input.size() * 2U);
    for (const unsigned char c : input) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4U) & 0x0FU]);
            out.push_back(kHex[c & 0x0FU]);
        }
    }
    return out;
}

PkceAuthClient::PkceAuthClient(IHttpTransport& transport,
                               std::string platformBaseUrl,
                               std::string webBaseUrl)
    : transport_(transport),
      platformBaseUrl_(trim_trailing_slash(std::move(platformBaseUrl))),
      webBaseUrl_(trim_trailing_slash(webBaseUrl.empty() ? "http://localhost:5173"
                                                         : std::move(webBaseUrl))) {}

PortableAuthSession PkceAuthClient::exchange_code(
    const std::string& authCode, const std::string& codeVerifier,
    const std::string& redirectUri, const std::string& deviceName,
    const std::string& platform) const {
    HttpRequest req;
    req.method = "POST";
    req.url = platformBaseUrl_ + "/api/v1/oauth/token";
    req.headers["Accept"] = "application/json";
    req.headers["Content-Type"] = "application/json; charset=utf-8";
    req.body = Json{{"code", authCode},
                    {"codeVerifier", codeVerifier},
                    {"clientId", "dyslexia-reader-desktop-cpp"},
                    {"redirectUri", redirectUri},
                    {"deviceName", deviceName},
                    {"platform", platform}}
                   .dump();
    const auto resp = transport_.send(req);
    if (resp.statusCode < 200 || resp.statusCode >= 300) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "PKCE token exchange failed with HTTP " +
                              std::to_string(resp.statusCode));
    }
    const auto optional_string = [](const Json& obj, const char* key)
        -> std::string {
        const auto it = obj.find(key);
        if (it != obj.end() && it->is_string()) {
            return it->get<std::string>();
        }
        return {};
    };
    try {
        const Json parsed = Json::parse(resp.body);
        if (!parsed.is_object()) {
            throw ReaderError(ReaderErrorCode::NetworkFailed,
                              "PKCE token response is not a JSON object");
        }
        PortableAuthSession session;
        session.accessToken = optional_string(parsed, "accessToken");
        session.refreshToken = optional_string(parsed, "refreshToken");
        std::int64_t expiresIn = 900;
        if (const auto it = parsed.find("expiresIn");
            it != parsed.end() &&
            (it->is_number_integer() || it->is_number_unsigned())) {
            expiresIn = it->get<std::int64_t>();
        }
        session.expiresAtEpochSec =
            current_epoch_seconds() + std::max<std::int64_t>(60, expiresIn);
        session.deviceId = optional_string(parsed, "deviceId");
        session.baseUrl = platformBaseUrl_;
        if (const auto userIt = parsed.find("user");
            userIt != parsed.end() && userIt->is_object()) {
            session.email = optional_string(*userIt, "email");
            session.displayName = optional_string(*userIt, "displayName");
            if (session.displayName.empty()) {
                session.displayName = optional_string(*userIt, "name");
            }
        }
        if (session.accessToken.empty()) {
            throw ReaderError(ReaderErrorCode::NetworkFailed,
                              "PKCE token response did not include accessToken");
        }
        return session;
    } catch (const ReaderError&) {
        throw;
    } catch (const Json::exception& exception) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          std::string("Invalid PKCE token response: ") +
                              exception.what());
    }
}

std::optional<PortableAuthSession> PkceAuthClient::refresh_session(
    const PortableAuthSession& current) const {
    if (current.refreshToken.empty()) {
        return current;
    }
    HttpRequest req;
    req.method = "POST";
    req.url = platformBaseUrl_ + "/api/v1/oauth/token";
    req.headers["Accept"] = "application/json";
    req.headers["Content-Type"] = "application/json; charset=utf-8";
    req.body = Json{{"grantType", "refresh_token"},
                    {"refreshToken", current.refreshToken}}
                   .dump();
    const auto resp = transport_.send(req);
    if (resp.statusCode == 401) {
        return std::nullopt;
    }
    if (resp.statusCode < 200 || resp.statusCode >= 300) {
        return current;
    }
    try {
        const Json parsed = Json::parse(resp.body);
        if (!parsed.is_object()) {
            return current;
        }
        const auto optional_string_or = [](const Json& obj, const char* key,
                                           const std::string& fallback) {
            const auto it = obj.find(key);
            if (it != obj.end() && it->is_string()) {
                return it->get<std::string>();
            }
            return fallback;
        };
        PortableAuthSession updated = current;
        updated.accessToken = optional_string_or(parsed, "accessToken", "");
        if (updated.accessToken.empty()) {
            return current;
        }
        updated.refreshToken =
            optional_string_or(parsed, "refreshToken", current.refreshToken);
        std::int64_t expiresIn = 900;
        if (const auto it = parsed.find("expiresIn");
            it != parsed.end() &&
            (it->is_number_integer() || it->is_number_unsigned())) {
            expiresIn = it->get<std::int64_t>();
        }
        updated.expiresAtEpochSec =
            current_epoch_seconds() + std::max<std::int64_t>(60, expiresIn);
        updated.deviceId =
            optional_string_or(parsed, "deviceId", current.deviceId);
        return updated;
    } catch (...) {
        return current;
    }
}

std::optional<PortableAuthSession> PkceAuthClient::refresh_if_needed(
    const PortableAuthSession& current, int refreshWindowSeconds) const {
    if (current.refreshToken.empty()) {
        return current;
    }
    if (current.expiresAtEpochSec > 0 &&
        current_epoch_seconds() + static_cast<std::int64_t>(refreshWindowSeconds) <
            current.expiresAtEpochSec) {
        return current;
    }
    return refresh_session(current);
}

PortableAuthSession PkceAuthClient::run_loopback_sign_in(
    const std::function<void(const std::string&)>& openBrowserUrl,
    const std::string& deviceName,
    const std::string& platform,
    int timeoutSeconds) const {
#if defined(_WIN32)
    (void)openBrowserUrl;
    (void)deviceName;
    (void)platform;
    (void)timeoutSeconds;
    throw ReaderError(ReaderErrorCode::NetworkFailed,
                      "Use WindowsPkceAuthClient on Windows");
#else
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not create loopback socket for PKCE sign-in");
    }
    struct FdGuard {
        int fd = -1;
        ~FdGuard() {
            if (fd >= 0) (void)::close(fd);
        }
    } listenerGuard{listener};

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listener, 1) != 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not bind loopback listener on 127.0.0.1");
    }
    socklen_t addrLen = sizeof(addr);
    if (::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &addrLen) != 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not read loopback port");
    }
    const unsigned short port = ntohs(addr.sin_port);
    const std::string codeVerifier = generate_random_base64url(32);
    const std::string codeChallenge = compute_pkce_s256_challenge(codeVerifier);
    const std::string state = generate_random_base64url(24);
    const std::string redirectUri =
        "http://127.0.0.1:" + std::to_string(port) + "/callback";
    const std::string consentUrl =
        webBaseUrl_ + "/oauth/consent?client_id=dyslexia-reader-desktop-cpp" +
        "&redirect_uri=" + url_encode_component(redirectUri) +
        "&code_challenge=" + url_encode_component(codeChallenge) +
        "&code_challenge_method=S256" +
        "&state=" + url_encode_component(state);

    openBrowserUrl(consentUrl);

    pollfd pfd{};
    pfd.fd = listener;
    pfd.events = POLLIN;
    const int ready = ::poll(&pfd, 1, timeoutSeconds * 1000);
    if (ready <= 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "PKCE sign-in timed out waiting for browser callback");
    }

    const int clientFd = ::accept(listener, nullptr, nullptr);
    if (clientFd < 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Failed accepting loopback OAuth callback");
    }
    FdGuard clientGuard{clientFd};

    char buf[4096]{};
    const ssize_t received = ::recv(clientFd, buf, sizeof(buf) - 1U, 0);
    const std::string rawReq(buf, received > 0 ? static_cast<std::size_t>(received) : 0U);

    static constexpr char kStaticHtmlResponse[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Security-Policy: default-src 'none'\r\n"
        "Connection: close\r\n\r\n"
        "<!doctype html><html><body><h2>Dyslexia Reader Sign-In Received</h2>"
        "<p>You can close this tab and return to Dyslexia Reader Desktop.</p>"
        "</body></html>";
    (void)::send(clientFd, kStaticHtmlResponse, sizeof(kStaticHtmlResponse) - 1U, 0);

    const std::size_t lineEnd = rawReq.find("\r\n");
    const std::string_view reqLine =
        lineEnd == std::string::npos ? std::string_view(rawReq)
                                     : std::string_view(rawReq).substr(0, lineEnd);
    const std::size_t qPos = reqLine.find('?');
    const std::size_t spPos =
        qPos == std::string_view::npos ? std::string_view::npos : reqLine.find(' ', qPos);
    if (qPos == std::string_view::npos || spPos == std::string_view::npos) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "OAuth callback did not include query parameters");
    }
    const std::string_view query = reqLine.substr(qPos + 1U, spPos - qPos - 1U);
    if (!query_param(query, "error").empty()) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Sign-in was denied or canceled by user");
    }
    const std::string returnedState = query_param(query, "state");
    if (!constant_time_equals(returnedState, state)) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "OAuth state mismatch (CSRF protection triggered)");
    }
    const std::string authCode = query_param(query, "code");
    if (authCode.empty()) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "OAuth callback did not contain an authorization code");
    }
    return exchange_code(authCode, codeVerifier, redirectUri, deviceName, platform);
#endif
}

}  // namespace dyslexia_reader::common
