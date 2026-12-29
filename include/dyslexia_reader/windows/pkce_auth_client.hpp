#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace dyslexia_reader::windows {

struct StoredAuthSession {
    std::string accessToken;
    std::string refreshToken;
    std::int64_t expiresAtEpochSec = 0;
    std::string email;
    std::string displayName;
    std::string deviceId;
};

class WindowsPkceAuthClient final {
public:
    WindowsPkceAuthClient(std::wstring platformBaseUrl = {},
                          std::wstring webBaseUrl = {});

    [[nodiscard]] static std::string generate_code_verifier();
    [[nodiscard]] static std::string compute_s256_challenge(
        const std::string& codeVerifier);
    [[nodiscard]] static std::string generate_state();

    [[nodiscard]] static bool save_session_dpapi(
        const StoredAuthSession& session,
        const std::wstring& targetName = L"DyslexiaReaderDesktop/OAuthToken");

    [[nodiscard]] static std::optional<StoredAuthSession> load_session_dpapi(
        const std::wstring& targetName = L"DyslexiaReaderDesktop/OAuthToken");

    static void clear_session_dpapi(
        const std::wstring& targetName = L"DyslexiaReaderDesktop/OAuthToken");

    [[nodiscard]] StoredAuthSession run_loopback_pkce_sign_in(
        int timeoutSeconds = 120) const;

    [[nodiscard]] std::optional<StoredAuthSession> refresh_session_if_needed(
        const StoredAuthSession& current,
        int refreshWindowSeconds = 60) const;

private:
    std::wstring platformBaseUrl_;
    std::wstring webBaseUrl_;
};

}  // namespace dyslexia_reader::windows
