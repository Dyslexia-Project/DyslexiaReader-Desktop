#pragma once

#include "dyslexia_reader/common/credential_store.hpp"
#include "dyslexia_reader/common/http.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace dyslexia_reader::common {

[[nodiscard]] std::string sha256_hex(std::string_view input);
[[nodiscard]] std::string compute_pkce_s256_challenge(std::string_view codeVerifier);
[[nodiscard]] std::string generate_random_base64url(std::size_t byteCount);
[[nodiscard]] std::string url_encode_component(std::string_view input);

class PkceAuthClient final {
public:
    PkceAuthClient(IHttpTransport& transport, std::string platformBaseUrl,
                   std::string webBaseUrl = {});

    [[nodiscard]] PortableAuthSession exchange_code(
        const std::string& authCode, const std::string& codeVerifier,
        const std::string& redirectUri, const std::string& deviceName,
        const std::string& platform) const;

    [[nodiscard]] std::optional<PortableAuthSession> refresh_session(
        const PortableAuthSession& current) const;

    [[nodiscard]] std::optional<PortableAuthSession> refresh_if_needed(
        const PortableAuthSession& current,
        int refreshWindowSeconds = 60) const;

    // Starts a strict 127.0.0.1 ephemeral loopback listener, invokes openBrowserUrl(consentUrl),
    // waits up to timeoutSeconds for the callback with constant-time state verification,
    // and exchanges the authorization code for a short-lived JWT + rotating refresh token.
    [[nodiscard]] PortableAuthSession run_loopback_sign_in(
        const std::function<void(const std::string&)>& openBrowserUrl,
        const std::string& deviceName,
        const std::string& platform,
        int timeoutSeconds = 120) const;

private:
    IHttpTransport& transport_;
    std::string platformBaseUrl_;
    std::string webBaseUrl_;
};

}  // namespace dyslexia_reader::common
