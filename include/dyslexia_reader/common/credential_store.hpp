#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace dyslexia_reader::common {

struct PortableAuthSession {
    std::string accessToken;
    std::string refreshToken;
    std::int64_t expiresAtEpochSec = 0;
    std::string email;
    std::string displayName;
    std::string deviceId;
    std::string baseUrl;
};

class SecureCredentialStore final {
public:
    explicit SecureCredentialStore(std::string accountKey = "platform-pkce-session");

    [[nodiscard]] bool save(const PortableAuthSession& session) const;
    [[nodiscard]] std::optional<PortableAuthSession> load() const;
    void clear() const;

    [[nodiscard]] static std::string serialize_session(
        const PortableAuthSession& session);
    [[nodiscard]] static std::optional<PortableAuthSession> parse_session(
        const std::string& jsonText);

private:
    std::string accountKey_;
};

}  // namespace dyslexia_reader::common
