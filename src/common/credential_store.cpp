#include "dyslexia_reader/common/credential_store.hpp"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(DYSLEXIA_HAS_LIBSECRET)
#include <libsecret/secret.h>
#endif
#endif

namespace dyslexia_reader::common {
namespace {

using Json = nlohmann::json;

#if defined(__APPLE__)
constexpr char kKeychainService[] = "org.dyslexia-project.reader";
#endif

#if defined(__linux__)
#if defined(DYSLEXIA_HAS_LIBSECRET)
const SecretSchema* session_secret_schema() noexcept {
    static const SecretSchema kSchema = {
        "org.dyslexia-project.reader.session",
        SECRET_SCHEMA_NONE,
        {
            {"account", SECRET_SCHEMA_ATTRIBUTE_STRING},
            {nullptr, static_cast<SecretSchemaAttributeType>(0)},
        },
        0,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
    };
    return &kSchema;
}
#endif

std::filesystem::path fallback_session_path(const std::string& accountKey) {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    std::filesystem::path root;
    if (xdg != nullptr && xdg[0] == '/') {
        root = std::filesystem::path(xdg);
    } else {
        const char* home = std::getenv("HOME");
        root = (home != nullptr && home[0] != '\0')
                   ? (std::filesystem::path(home) / ".config")
                   : std::filesystem::temp_directory_path();
    }
    std::string safeName;
    for (const char ch : accountKey) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_') {
            safeName.push_back(ch);
        }
    }
    if (safeName.empty()) {
        safeName = "session";
    }
    return root / "dyslexia-reader" / (safeName + ".json");
}

bool write_restricted_file(const std::filesystem::path& path,
                           const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }
    (void)::chmod(path.parent_path().c_str(), 0700);
    const int fd =
        ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    (void)::fchmod(fd, 0600);
    std::size_t written = 0;
    while (written < content.size()) {
        const ssize_t n =
            ::write(fd, content.data() + written, content.size() - written);
        if (n <= 0) {
            (void)::close(fd);
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    return ::close(fd) == 0;
}

std::optional<std::string> read_restricted_file(
    const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return std::nullopt;
    }
    std::string content((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    if (content.empty()) {
        return std::nullopt;
    }
    return content;
}
#endif

}  // namespace

SecureCredentialStore::SecureCredentialStore(std::string accountKey)
    : accountKey_(std::move(accountKey)) {}

std::string SecureCredentialStore::serialize_session(
    const PortableAuthSession& session) {
    return Json{{"accessToken", session.accessToken},
                {"refreshToken", session.refreshToken},
                {"expiresAtEpochSec", session.expiresAtEpochSec},
                {"email", session.email},
                {"displayName", session.displayName},
                {"deviceId", session.deviceId},
                {"baseUrl", session.baseUrl}}
        .dump();
}

std::optional<PortableAuthSession> SecureCredentialStore::parse_session(
    const std::string& jsonText) {
    try {
        const Json doc = Json::parse(jsonText);
        if (!doc.is_object()) {
            return std::nullopt;
        }
        PortableAuthSession out;
        out.accessToken = doc.value("accessToken", "");
        out.refreshToken = doc.value("refreshToken", "");
        out.expiresAtEpochSec = doc.value("expiresAtEpochSec", std::int64_t{0});
        out.email = doc.value("email", "");
        out.displayName = doc.value("displayName", "");
        out.deviceId = doc.value("deviceId", "");
        out.baseUrl = doc.value("baseUrl", "");
        if (out.accessToken.empty()) {
            return std::nullopt;
        }
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

bool SecureCredentialStore::save(const PortableAuthSession& session) const {
    const std::string payload = serialize_session(session);
#if defined(__APPLE__)
    CFStringRef service = CFStringCreateWithCString(
        kCFAllocatorDefault, kKeychainService, kCFStringEncodingUTF8);
    CFStringRef account = CFStringCreateWithCString(
        kCFAllocatorDefault, accountKey_.c_str(), kCFStringEncodingUTF8);
    CFDataRef data = CFDataCreate(
        kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(payload.data()),
        static_cast<CFIndex>(payload.size()));
    if (!service || !account || !data) {
        if (service) CFRelease(service);
        if (account) CFRelease(account);
        if (data) CFRelease(data);
        return false;
    }

    const void* deleteKeys[] = {kSecClass, kSecAttrService, kSecAttrAccount};
    const void* deleteVals[] = {kSecClassGenericPassword, service, account};
    CFDictionaryRef deleteQuery = CFDictionaryCreate(
        kCFAllocatorDefault, deleteKeys, deleteVals, 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    (void)SecItemDelete(deleteQuery);
    CFRelease(deleteQuery);

    const void* addKeys[] = {kSecClass, kSecAttrService, kSecAttrAccount,
                             kSecValueData, kSecAttrAccessible};
    const void* addVals[] = {kSecClassGenericPassword, service, account, data,
                             kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly};
    CFDictionaryRef addQuery = CFDictionaryCreate(
        kCFAllocatorDefault, addKeys, addVals, 5,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const OSStatus status = SecItemAdd(addQuery, nullptr);
    CFRelease(addQuery);
    CFRelease(service);
    CFRelease(account);
    CFRelease(data);
    return status == errSecSuccess;
#elif defined(__linux__)
#if defined(DYSLEXIA_HAS_LIBSECRET)
    GError* err = nullptr;
    const gboolean ok = secret_password_store_sync(
        session_secret_schema(), SECRET_COLLECTION_DEFAULT,
        "Dyslexia Reader Platform Session", payload.c_str(), nullptr, &err,
        "account", accountKey_.c_str(), nullptr);
    if (err == nullptr && ok == TRUE) {
        return true;
    }
    if (err != nullptr) {
        g_error_free(err);
    }
#endif
    return write_restricted_file(fallback_session_path(accountKey_), payload);
#else
    (void)payload;
    return false;
#endif
}

std::optional<PortableAuthSession> SecureCredentialStore::load() const {
#if defined(__APPLE__)
    CFStringRef service = CFStringCreateWithCString(
        kCFAllocatorDefault, kKeychainService, kCFStringEncodingUTF8);
    CFStringRef account = CFStringCreateWithCString(
        kCFAllocatorDefault, accountKey_.c_str(), kCFStringEncodingUTF8);
    if (!service || !account) {
        if (service) CFRelease(service);
        if (account) CFRelease(account);
        return std::nullopt;
    }
    const void* keys[] = {kSecClass, kSecAttrService, kSecAttrAccount,
                          kSecReturnData, kSecMatchLimit};
    const void* vals[] = {kSecClassGenericPassword, service, account,
                          kCFBooleanTrue, kSecMatchLimitOne};
    CFDictionaryRef query = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 5,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFTypeRef result = nullptr;
    const OSStatus status = SecItemCopyMatching(query, &result);
    CFRelease(query);
    CFRelease(service);
    CFRelease(account);
    if (status != errSecSuccess || result == nullptr) {
        return std::nullopt;
    }
    std::string payload;
    if (CFGetTypeID(result) == CFDataGetTypeID()) {
        auto data = static_cast<CFDataRef>(result);
        const auto* bytes = reinterpret_cast<const char*>(CFDataGetBytePtr(data));
        const auto len = static_cast<std::size_t>(CFDataGetLength(data));
        if (bytes != nullptr && len > 0) {
            payload.assign(bytes, len);
        }
    }
    CFRelease(result);
    return payload.empty() ? std::nullopt : parse_session(payload);
#elif defined(__linux__)
#if defined(DYSLEXIA_HAS_LIBSECRET)
    GError* err = nullptr;
    gchar* secret = secret_password_lookup_sync(
        session_secret_schema(), nullptr, &err,
        "account", accountKey_.c_str(), nullptr);
    if (err == nullptr && secret != nullptr) {
        std::string payload(secret);
        secret_password_free(secret);
        return parse_session(payload);
    }
    if (err != nullptr) {
        g_error_free(err);
    }
#endif
    const auto raw = read_restricted_file(fallback_session_path(accountKey_));
    return raw.has_value() ? parse_session(*raw) : std::nullopt;
#else
    return std::nullopt;
#endif
}

void SecureCredentialStore::clear() const {
#if defined(__APPLE__)
    CFStringRef service = CFStringCreateWithCString(
        kCFAllocatorDefault, kKeychainService, kCFStringEncodingUTF8);
    CFStringRef account = CFStringCreateWithCString(
        kCFAllocatorDefault, accountKey_.c_str(), kCFStringEncodingUTF8);
    if (!service || !account) {
        if (service) CFRelease(service);
        if (account) CFRelease(account);
        return;
    }
    const void* keys[] = {kSecClass, kSecAttrService, kSecAttrAccount};
    const void* vals[] = {kSecClassGenericPassword, service, account};
    CFDictionaryRef query = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    (void)SecItemDelete(query);
    CFRelease(query);
    CFRelease(service);
    CFRelease(account);
#elif defined(__linux__)
#if defined(DYSLEXIA_HAS_LIBSECRET)
    GError* err = nullptr;
    (void)secret_password_clear_sync(
        session_secret_schema(), nullptr, &err,
        "account", accountKey_.c_str(), nullptr);
    if (err != nullptr) {
        g_error_free(err);
    }
#endif
    std::error_code ec;
    std::filesystem::remove(fallback_session_path(accountKey_), ec);
#endif
}

}  // namespace dyslexia_reader::common
