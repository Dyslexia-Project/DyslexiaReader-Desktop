#include "dyslexia_reader/windows/pkce_auth_client.hpp"

#include "dyslexia_reader/domain.hpp"
#include "dyslexia_reader/windows/platform_profile_client.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <dpapi.h>
#include <shellapi.h>
#include <wincred.h>
#include <winhttp.h>

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace dyslexia_reader::windows {
namespace {

using Json = nlohmann::json;

std::string base64url_no_pad(const unsigned char* data, std::size_t len) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (std::size_t i = 0; i < len; i += 3) {
        const std::uint32_t b0 = data[i];
        const std::uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
        const std::uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
        const std::uint32_t n = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kTable[(n >> 18) & 0x3F]);
        out.push_back(kTable[(n >> 12) & 0x3F]);
        if (i + 1 < len) out.push_back(kTable[(n >> 6) & 0x3F]);
        if (i + 2 < len) out.push_back(kTable[n & 0x3F]);
    }
    return out;
}

bool constant_time_equals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

std::wstring utf8_to_wide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int len = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                        wide.data(), len);
    return wide;
}

std::string url_encode(const std::string& input) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : input) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string url_decode(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    auto hexVal = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            const int hi = hexVal(input[i + 1]);
            const int lo = hexVal(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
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

std::string query_param(const std::string& query, const std::string& key) {
    std::size_t pos = 0;
    while (pos < query.size()) {
        std::size_t amp = query.find('&', pos);
        if (amp == std::string::npos) amp = query.size();
        const std::string pair = query.substr(pos, amp - pos);
        const std::size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.substr(0, eq) == key) {
            return url_decode(pair.substr(eq + 1));
        }
        pos = amp + 1;
    }
    return {};
}

bool is_loopback_host(const std::wstring& host) {
    return _wcsicmp(host.c_str(), L"localhost") == 0 ||
           host == L"127.0.0.1" || host == L"::1" || host == L"[::1]";
}

struct WinHttpHandle {
    HINTERNET handle = nullptr;
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET h) noexcept : handle(h) {}
    ~WinHttpHandle() {
        if (handle != nullptr) WinHttpCloseHandle(handle);
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
};

}  // namespace

WindowsPkceAuthClient::WindowsPkceAuthClient(std::wstring platformBaseUrl,
                                             std::wstring webBaseUrl)
    : platformBaseUrl_(
          platformBaseUrl.empty()
              ? WindowsPlatformProfileClient::default_platform_base_url()
              : std::move(platformBaseUrl)),
      webBaseUrl_(webBaseUrl.empty()
                      ? WindowsPlatformProfileClient::default_web_playground_url()
                      : std::move(webBaseUrl)) {}

std::string WindowsPkceAuthClient::generate_code_verifier() {
    std::array<unsigned char, 32> bytes{};
    if (BCryptGenRandom(nullptr, bytes.data(),
                        static_cast<ULONG>(bytes.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "BCryptGenRandom failed while creating PKCE verifier");
    }
    return base64url_no_pad(bytes.data(), bytes.size());
}

std::string WindowsPkceAuthClient::compute_s256_challenge(
    const std::string& codeVerifier) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "SHA-256 provider unavailable for PKCE challenge");
    }
    std::array<unsigned char, 32> hash{};
    const NTSTATUS status = BCryptHash(
        alg, nullptr, 0,
        reinterpret_cast<PUCHAR>(const_cast<char*>(codeVerifier.data())),
        static_cast<ULONG>(codeVerifier.size()),
        hash.data(), static_cast<ULONG>(hash.size()));
    BCryptCloseAlgorithmProvider(alg, 0);
    if (status < 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Failed computing PKCE S256 challenge");
    }
    return base64url_no_pad(hash.data(), hash.size());
}

std::string WindowsPkceAuthClient::generate_state() {
    std::array<unsigned char, 24> bytes{};
    if (BCryptGenRandom(nullptr, bytes.data(),
                        static_cast<ULONG>(bytes.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "BCryptGenRandom failed while creating OAuth state");
    }
    return base64url_no_pad(bytes.data(), bytes.size());
}

bool WindowsPkceAuthClient::save_session_dpapi(
    const StoredAuthSession& session,
    const std::wstring& targetName) {
    const std::string serialized =
        Json{{"accessToken", session.accessToken},
             {"refreshToken", session.refreshToken},
             {"expiresAtEpochSec", session.expiresAtEpochSec},
             {"email", session.email},
             {"displayName", session.displayName},
             {"deviceId", session.deviceId}}
            .dump();

    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(serialized.data()));
    inBlob.cbData = static_cast<DWORD>(serialized.size());
    DATA_BLOB outBlob{};
    if (!CryptProtectData(&inBlob, L"DyslexiaReaderDesktopOAuth", nullptr,
                          nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
        return false;
    }

    CREDENTIALW cred{};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = const_cast<LPWSTR>(targetName.c_str());
    cred.CredentialBlobSize = outBlob.cbData;
    cred.CredentialBlob = outBlob.pbData;
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    cred.UserName = const_cast<LPWSTR>(L"DyslexiaReaderDesktop");
    const BOOL ok = CredWriteW(&cred, 0);
    SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);
    return ok == TRUE;
}

std::optional<StoredAuthSession> WindowsPkceAuthClient::load_session_dpapi(
    const std::wstring& targetName) {
    PCREDENTIALW rawCred = nullptr;
    if (!CredReadW(targetName.c_str(), CRED_TYPE_GENERIC, 0, &rawCred) ||
        rawCred == nullptr) {
        return std::nullopt;
    }

    DATA_BLOB inBlob{};
    inBlob.pbData = rawCred->CredentialBlob;
    inBlob.cbData = rawCred->CredentialBlobSize;
    DATA_BLOB outBlob{};
    const BOOL decrypted = CryptUnprotectData(
        &inBlob, nullptr, nullptr, nullptr, nullptr,
        CRYPTPROTECT_UI_FORBIDDEN, &outBlob);
    CredFree(rawCred);
    if (!decrypted || outBlob.pbData == nullptr || outBlob.cbData == 0) {
        return std::nullopt;
    }

    std::string plain(reinterpret_cast<const char*>(outBlob.pbData),
                      outBlob.cbData);
    SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);

    try {
        const Json doc = Json::parse(plain);
        if (!doc.is_object()) return std::nullopt;
        StoredAuthSession session;
        session.accessToken = doc.value("accessToken", "");
        session.refreshToken = doc.value("refreshToken", "");
        session.expiresAtEpochSec = doc.value("expiresAtEpochSec", std::int64_t{0});
        session.email = doc.value("email", "");
        session.displayName = doc.value("displayName", "");
        session.deviceId = doc.value("deviceId", "");
        if (session.accessToken.empty()) return std::nullopt;
        return session;
    } catch (...) {
        return std::nullopt;
    }
}

void WindowsPkceAuthClient::clear_session_dpapi(
    const std::wstring& targetName) {
    CredDeleteW(targetName.c_str(), CRED_TYPE_GENERIC, 0);
}

StoredAuthSession WindowsPkceAuthClient::run_loopback_pkce_sign_in(
    int timeoutSeconds) const {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "WSAStartup failed for PKCE loopback");
    }
    struct WsaGuard {
        ~WsaGuard() { WSACleanup(); }
    } wsaGuard;

    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not create loopback socket");
    }
    struct SocketGuard {
        SOCKET s;
        ~SocketGuard() {
            if (s != INVALID_SOCKET) closesocket(s);
        }
    } listenerGuard{listener};

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // Strictly 127.0.0.1
    addr.sin_port = 0;  // Ephemeral port
    if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(listener, 1) != 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not bind loopback listener on 127.0.0.1");
    }

    int addrLen = sizeof(addr);
    if (getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &addrLen) != 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not determine loopback port");
    }
    const unsigned short port = ntohs(addr.sin_port);

    const std::string codeVerifier = generate_code_verifier();
    const std::string codeChallenge = compute_s256_challenge(codeVerifier);
    const std::string state = generate_state();
    const std::string redirectUri =
        "http://127.0.0.1:" + std::to_string(port) + "/callback";

    std::wstring webBase = webBaseUrl_;
    while (!webBase.empty() && webBase.back() == L'/') {
        webBase.pop_back();
    }
    const std::wstring consentUrl =
        webBase + L"/oauth/consent?client_id=dyslexia-reader-desktop-cpp"
        L"&redirect_uri=" + utf8_to_wide(url_encode(redirectUri)) +
        L"&code_challenge=" + utf8_to_wide(url_encode(codeChallenge)) +
        L"&code_challenge_method=S256"
        L"&state=" + utf8_to_wide(url_encode(state));

    if (reinterpret_cast<INT_PTR>(ShellExecuteW(
            nullptr, L"open", consentUrl.c_str(), nullptr, nullptr,
            SW_SHOWNORMAL)) <= 32) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not launch system browser for PKCE sign-in");
    }

    fd_set readSet{};
    FD_ZERO(&readSet);
    FD_SET(listener, &readSet);
    timeval tv{};
    tv.tv_sec = timeoutSeconds;
    tv.tv_usec = 0;
    const int ready = select(0, &readSet, nullptr, nullptr, &tv);
    if (ready <= 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "PKCE sign-in timed out waiting for browser callback");
    }

    SOCKET clientSock = accept(listener, nullptr, nullptr);
    if (clientSock == INVALID_SOCKET) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Failed accepting loopback OAuth callback");
    }
    SocketGuard clientGuard{clientSock};

    DWORD recvTimeoutMs = 5000;
    setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&recvTimeoutMs),
               sizeof(recvTimeoutMs));

    char buf[4096]{};
    const int received = recv(clientSock, buf, sizeof(buf) - 1, 0);
    const std::string rawReq(buf, received > 0 ? received : 0);

    static constexpr char kStaticHtmlResponse[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Security-Policy: default-src 'none'\r\n"
        "Connection: close\r\n\r\n"
        "<!doctype html><html><body><h2>Dyslexia Reader Sign-In Received</h2>"
        "<p>You can close this tab and return to Dyslexia Reader Desktop.</p>"
        "</body></html>";
    send(clientSock, kStaticHtmlResponse,
         static_cast<int>(sizeof(kStaticHtmlResponse) - 1), 0);

    const std::size_t lineEnd = rawReq.find("\r\n");
    const std::string reqLine =
        lineEnd == std::string::npos ? rawReq : rawReq.substr(0, lineEnd);
    const std::size_t qPos = reqLine.find('?');
    const std::size_t spPos =
        qPos == std::string::npos ? std::string::npos : reqLine.find(' ', qPos);
    if (qPos == std::string::npos || spPos == std::string::npos) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "OAuth callback did not include query parameters");
    }
    const std::string query = reqLine.substr(qPos + 1, spPos - qPos - 1);
    const std::string errParam = query_param(query, "error");
    if (!errParam.empty()) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Sign-in was denied or cancelled by user");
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

    // Exchange authorization code + S256 verifier at POST /api/v1/oauth/token
    const std::size_t bufLen = platformBaseUrl_.size() + 1;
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
    if (!WinHttpCrackUrl(platformBaseUrl_.c_str(),
                         static_cast<DWORD>(platformBaseUrl_.size()), 0,
                         &components)) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Invalid Platform URL for PKCE token exchange");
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
    const std::wstring tokenPath = urlPath + L"/api/v1/oauth/token";

    wchar_t compName[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD compLen = MAX_COMPUTERNAME_LENGTH + 1;
    std::string deviceName = "Windows Desktop";
    if (GetComputerNameW(compName, &compLen) && compLen > 0) {
        std::wstring wideName(compName, compLen);
        int utf8Len = WideCharToMultiByte(CP_UTF8, 0, wideName.data(),
                                          static_cast<int>(wideName.size()),
                                          nullptr, 0, nullptr, nullptr);
        if (utf8Len > 0) {
            deviceName.assign(static_cast<std::size_t>(utf8Len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, wideName.data(),
                                static_cast<int>(wideName.size()),
                                deviceName.data(), utf8Len, nullptr, nullptr);
        }
    }

    const std::string tokenBody =
        Json{{"code", authCode},
             {"codeVerifier", codeVerifier},
             {"clientId", "dyslexia-reader-desktop-cpp"},
             {"redirectUri", redirectUri},
             {"deviceName", deviceName},
             {"platform", "Windows"}}
            .dump();

    WinHttpHandle session(WinHttpOpen(L"DyslexiaReader-Desktop/1.0",
                                      WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME,
                                      WINHTTP_NO_PROXY_BYPASS, 0));
    WinHttpHandle conn(
        WinHttpConnect(session.handle, host.c_str(), components.nPort, 0));
    WinHttpHandle req(WinHttpOpenRequest(
        conn.handle, L"POST", tokenPath.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, useTls ? WINHTTP_FLAG_SECURE : 0));
    if (!req.handle) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Failed creating PKCE token exchange request");
    }

    const std::wstring headers =
        L"Accept: application/json\r\nContent-Type: application/json\r\n";
    if (!WinHttpSendRequest(req.handle, headers.c_str(),
                            static_cast<DWORD>(headers.size()),
                            const_cast<char*>(tokenBody.data()),
                            static_cast<DWORD>(tokenBody.size()),
                            static_cast<DWORD>(tokenBody.size()), 0) ||
        !WinHttpReceiveResponse(req.handle, nullptr)) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Failed contacting Platform /api/v1/oauth/token");
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(req.handle,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
                        WINHTTP_NO_HEADER_INDEX);

    std::string resp;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.handle, &avail) || avail == 0) break;
        const std::size_t off = resp.size();
        resp.resize(off + avail);
        DWORD readBytes = 0;
        if (!WinHttpReadData(req.handle, resp.data() + off, avail, &readBytes)) break;
        resp.resize(off + readBytes);
    }

    if (statusCode < 200 || statusCode >= 300) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "PKCE token exchange failed with HTTP " +
                              std::to_string(statusCode));
    }

    const Json parsed = Json::parse(resp);
    StoredAuthSession out;
    out.accessToken = parsed.value("accessToken", "");
    out.refreshToken = parsed.value("refreshToken", "");
    const auto expiresIn = parsed.value("expiresIn", std::int64_t{900});
    const auto nowSec = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    out.expiresAtEpochSec = nowSec + std::max<std::int64_t>(60, expiresIn);
    out.deviceId = parsed.value("deviceId", "");
    if (parsed.contains("user") && parsed["user"].is_object()) {
        out.email = parsed["user"].value("email", "");
        out.displayName = parsed["user"].value("name", "");
    }
    if (out.accessToken.empty()) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "PKCE token response did not include accessToken");
    }
    (void)save_session_dpapi(out);
    return out;
}

std::optional<StoredAuthSession> WindowsPkceAuthClient::refresh_session_if_needed(
    const StoredAuthSession& current,
    int refreshWindowSeconds) const {
    if (current.refreshToken.empty()) {
        return current;
    }
    const auto nowSec = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    if (current.expiresAtEpochSec > 0 &&
        nowSec + static_cast<std::int64_t>(refreshWindowSeconds) <
            current.expiresAtEpochSec) {
        return current;
    }

    const std::size_t bufLen = platformBaseUrl_.size() + 1;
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
    if (!WinHttpCrackUrl(platformBaseUrl_.c_str(),
                         static_cast<DWORD>(platformBaseUrl_.size()), 0,
                         &components)) {
        return current;
    }
    scheme.resize(components.dwSchemeLength);
    host.resize(components.dwHostNameLength);
    urlPath.resize(components.dwUrlPathLength);
    const bool useTls = (_wcsicmp(scheme.c_str(), L"https") == 0);
    if (!useTls && !(_wcsicmp(scheme.c_str(), L"http") == 0 &&
                     is_loopback_host(host))) {
        return current;
    }
    while (!urlPath.empty() && urlPath.back() == L'/') {
        urlPath.pop_back();
    }
    const std::wstring tokenPath = urlPath + L"/api/v1/oauth/token";
    const std::string body =
        Json{{"grantType", "refresh_token"},
             {"refreshToken", current.refreshToken}}
            .dump();

    WinHttpHandle session(WinHttpOpen(L"DyslexiaReader-Desktop/1.0",
                                      WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME,
                                      WINHTTP_NO_PROXY_BYPASS, 0));
    WinHttpHandle conn(
        WinHttpConnect(session.handle, host.c_str(), components.nPort, 0));
    WinHttpHandle req(WinHttpOpenRequest(
        conn.handle, L"POST", tokenPath.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, useTls ? WINHTTP_FLAG_SECURE : 0));
    if (!req.handle) {
        return current;
    }
    const std::wstring headers =
        L"Accept: application/json\r\nContent-Type: application/json\r\n";
    if (!WinHttpSendRequest(req.handle, headers.c_str(),
                            static_cast<DWORD>(headers.size()),
                            const_cast<char*>(body.data()),
                            static_cast<DWORD>(body.size()),
                            static_cast<DWORD>(body.size()), 0) ||
        !WinHttpReceiveResponse(req.handle, nullptr)) {
        return current;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(req.handle,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
                        WINHTTP_NO_HEADER_INDEX);
    if (statusCode == 401) {
        clear_session_dpapi();
        return std::nullopt;
    }
    if (statusCode < 200 || statusCode >= 300) {
        return current;
    }

    std::string resp;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req.handle, &avail) || avail == 0) break;
        const std::size_t off = resp.size();
        resp.resize(off + avail);
        DWORD readBytes = 0;
        if (!WinHttpReadData(req.handle, resp.data() + off, avail, &readBytes)) break;
        resp.resize(off + readBytes);
    }

    try {
        const Json parsed = Json::parse(resp);
        StoredAuthSession updated = current;
        updated.accessToken = parsed.value("accessToken", "");
        if (updated.accessToken.empty()) {
            return current;
        }
        updated.refreshToken = parsed.value("refreshToken", current.refreshToken);
        const auto expiresIn = parsed.value("expiresIn", std::int64_t{900});
        updated.expiresAtEpochSec = nowSec + std::max<std::int64_t>(60, expiresIn);
        updated.deviceId = parsed.value("deviceId", current.deviceId);
        (void)save_session_dpapi(updated);
        return updated;
    } catch (...) {
        return current;
    }
}

}  // namespace dyslexia_reader::windows
