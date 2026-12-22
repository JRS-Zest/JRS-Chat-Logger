#include "voicevox_client.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr size_t kMaxResponseBytes = 16u * 1024u * 1024u;

struct WinHttpHandle {
    HINTERNET handle = nullptr;

    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET h) : handle(h) {}
    ~WinHttpHandle() {
        if (handle) WinHttpCloseHandle(handle);
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;

    HINTERNET get() const { return handle; }
    explicit operator bool() const { return handle != nullptr; }
};

std::wstring Trim(const std::wstring& value) {
    size_t begin = 0;
    size_t end = value.size();
    while (begin < end && std::iswspace(value[begin])) ++begin;
    while (end > begin && std::iswspace(value[end - 1])) --end;
    return value.substr(begin, end - begin);
}

std::wstring Utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    int length = MultiByteToWideChar(CP_UTF8, 0, value.data(),
                                     static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                        result.data(), length);
    return result;
}

std::string WideToUtf8(const std::wstring& value) {
    if (value.empty()) return {};
    int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                     static_cast<int>(value.size()), nullptr, 0,
                                     nullptr, nullptr);
    if (length <= 0) {
        length = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                     static_cast<int>(value.size()), nullptr, 0,
                                     nullptr, nullptr);
        if (length <= 0) return {};
    }
    std::string result(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                        result.data(), length, nullptr, nullptr);
    return result;
}

std::wstring WinHttpErrorText(DWORD code) {
    switch (code) {
        case ERROR_WINHTTP_CANNOT_CONNECT:
            return L"VOICEVOXに接続できません（起動していない可能性があります）";
        case ERROR_WINHTTP_TIMEOUT:
            return L"接続がタイムアウトしました";
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:
            return L"ホスト名を解決できません";
        case ERROR_WINHTTP_CONNECTION_ERROR:
            return L"接続エラーが発生しました";
        case ERROR_WINHTTP_INVALID_URL:
            return L"URLが不正です";
        case ERROR_WINHTTP_UNRECOGNIZED_SCHEME:
            return L"URLのスキームが不正です";
        default:
            return L"WinHTTPエラー " + std::to_wstring(code);
    }
}

std::wstring NormalizeUrl(const std::wstring& url) {
    std::wstring normalized = Trim(url);
    if (normalized.empty()) normalized = L"http://127.0.0.1:50021";
    if (normalized.find(L"://") == std::wstring::npos) {
        normalized = L"http://" + normalized;
    }
    return normalized;
}

struct BaseUrl {
    bool secure = false;
    std::wstring host;
    INTERNET_PORT port = 80;
    std::wstring pathPrefix;
};

bool ParseBaseUrl(const std::wstring& url, BaseUrl& result, std::wstring& error) {
    std::wstring normalized = NormalizeUrl(url);

    URL_COMPONENTS components{};
    components.dwStructSize = sizeof(components);
    components.dwHostNameLength = static_cast<DWORD>(-1);
    components.dwUrlPathLength = static_cast<DWORD>(-1);
    components.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!WinHttpCrackUrl(normalized.c_str(), static_cast<DWORD>(normalized.size()),
                         0, &components)) {
        error = WinHttpErrorText(GetLastError());
        return false;
    }

    if (components.nScheme != INTERNET_SCHEME_HTTP &&
        components.nScheme != INTERNET_SCHEME_HTTPS) {
        error = L"http または https のURLを指定してください";
        return false;
    }

    result.secure = (components.nScheme == INTERNET_SCHEME_HTTPS);
    result.host.assign(components.lpszHostName, components.dwHostNameLength);
    result.port = components.nPort ? components.nPort : (result.secure ? 443 : 80);

    const wchar_t* path = components.lpszUrlPath ? components.lpszUrlPath : L"";
    result.pathPrefix.assign(path, components.dwUrlPathLength);
    while (!result.pathPrefix.empty() && result.pathPrefix.back() == L'/') {
        result.pathPrefix.pop_back();
    }
    if (!result.pathPrefix.empty() && result.pathPrefix.front() != L'/') {
        result.pathPrefix.insert(result.pathPrefix.begin(), L'/');
    }

    if (result.host.empty()) {
        error = L"URLにホスト名がありません";
        return false;
    }
    return true;
}

bool HttpRequest(const BaseUrl& base, const std::wstring& method,
                 const std::wstring& path, const std::wstring& contentType,
                 const std::vector<uint8_t>& requestBody,
                 std::vector<uint8_t>& responseBody, DWORD& statusCode,
                 std::wstring& error, int timeoutMs) {
    WinHttpHandle session(WinHttpOpen(
        L"RSCopyChatLogger/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) {
        error = L"WinHTTPの初期化に失敗しました: " + WinHttpErrorText(GetLastError());
        return false;
    }

    int timeout = timeoutMs > 0 ? timeoutMs : 4000;
    WinHttpSetTimeouts(session.get(), 400, 500, timeout, timeout);

    WinHttpHandle connection(WinHttpConnect(session.get(), base.host.c_str(), base.port, 0));
    if (!connection) {
        error = WinHttpErrorText(GetLastError());
        return false;
    }

    DWORD flags = base.secure ? WINHTTP_FLAG_SECURE : 0;
    WinHttpHandle request(WinHttpOpenRequest(
        connection.get(), method.c_str(), path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!request) {
        error = WinHttpErrorText(GetLastError());
        return false;
    }

    std::wstring headers;
    if (!contentType.empty()) {
        headers = L"Content-Type: " + contentType + L"\r\n";
    }

    LPVOID bodyPointer = requestBody.empty()
        ? WINHTTP_NO_REQUEST_DATA
        : const_cast<uint8_t*>(requestBody.data());
    DWORD bodyLength = static_cast<DWORD>(requestBody.size());

    if (!WinHttpSendRequest(
            request.get(),
            headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
            headers.empty() ? 0 : static_cast<DWORD>(-1),
            bodyPointer, bodyLength, bodyLength, 0)) {
        error = WinHttpErrorText(GetLastError());
        return false;
    }

    if (!WinHttpReceiveResponse(request.get(), nullptr)) {
        error = WinHttpErrorText(GetLastError());
        return false;
    }

    DWORD code = 0;
    DWORD codeSize = sizeof(code);
    if (!WinHttpQueryHeaders(
            request.get(),
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &code, &codeSize,
            WINHTTP_NO_HEADER_INDEX)) {
        error = WinHttpErrorText(GetLastError());
        return false;
    }
    statusCode = code;

    responseBody.clear();
    DWORD available = 0;
    while (WinHttpQueryDataAvailable(request.get(), &available) && available > 0) {
        if (responseBody.size() + available > kMaxResponseBytes) {
            error = L"VOICEVOXの応答が大きすぎます";
            return false;
        }

        size_t oldSize = responseBody.size();
        responseBody.resize(oldSize + available);
        DWORD read = 0;
        if (!WinHttpReadData(request.get(), responseBody.data() + oldSize,
                             available, &read)) {
            error = WinHttpErrorText(GetLastError());
            return false;
        }
        responseBody.resize(oldSize + read);
    }

    if (statusCode < 200 || statusCode >= 300) {
        error = L"VOICEVOXがHTTP " + std::to_wstring(statusCode) + L" を返しました";
        return false;
    }
    return true;
}

std::wstring UrlEncode(const std::wstring& text) {
    std::string utf8 = WideToUtf8(text);
    static const wchar_t hex[] = L"0123456789ABCDEF";
    std::wstring result;
    result.reserve(utf8.size() * 3);

    for (unsigned char c : utf8) {
        const bool unreserved =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~';
        if (unreserved) {
            result.push_back(static_cast<wchar_t>(c));
        } else {
            result.push_back(L'%');
            result.push_back(hex[(c >> 4) & 0x0F]);
            result.push_back(hex[c & 0x0F]);
        }
    }
    return result;
}

// /speakers のJSONから、キャラクター名とスタイルIDだけを取り出す軽量パーサー。
// /audio_query の既知の数値フィールドを書き換える。
// intonationScale はトップレベルに1つだけ存在する。
std::string SetJsonNumberField(const std::string& json, const char* key, float value) {
    size_t keyPos = json.find(key);
    if (keyPos == std::string::npos) return json;

    size_t colon = json.find(':', keyPos + std::strlen(key));
    if (colon == std::string::npos) return json;

    size_t start = json.find_first_of("-0123456789", colon + 1);
    if (start == std::string::npos) return json;

    size_t end = start;
    while (end < json.size()) {
        unsigned char c = static_cast<unsigned char>(json[end]);
        if (std::isdigit(c) || c == '.' || c == '-' || c == '+' ||
            c == 'e' || c == 'E') {
            ++end;
        } else {
            break;
        }
    }

    std::string result = json;
    result.replace(start, end - start, std::to_string(value));
    return result;
}

class SpeakerJsonReader {
public:
    explicit SpeakerJsonReader(const std::string& json) : json_(json) {}

    bool Parse(std::vector<VoiceVoxStyle>& styles) {
        if (json_.size() >= 3 &&
            static_cast<unsigned char>(json_[0]) == 0xEF &&
            static_cast<unsigned char>(json_[1]) == 0xBB &&
            static_cast<unsigned char>(json_[2]) == 0xBF) {
            position_ = 3;
        }

        SkipWhitespace();
        if (!Consume('[')) return false;
        SkipWhitespace();
        if (Consume(']')) return true;

        while (true) {
            std::wstring characterName;
            std::vector<std::pair<int, std::wstring>> characterStyles;
            if (!ParseCharacter(characterName, characterStyles)) return false;

            for (auto& item : characterStyles) {
                VoiceVoxStyle style;
                style.id = item.first;
                style.character = characterName;
                style.style = std::move(item.second);
                styles.push_back(std::move(style));
            }

            SkipWhitespace();
            if (Consume(',')) {
                SkipWhitespace();
                continue;
            }
            if (Consume(']')) break;
            return false;
        }
        return true;
    }

    size_t Position() const { return position_; }

private:
    bool ParseCharacter(std::wstring& characterName,
                        std::vector<std::pair<int, std::wstring>>& styles) {
        SkipWhitespace();
        if (!Consume('{')) return false;
        SkipWhitespace();
        if (Consume('}')) return true;

        while (true) {
            std::wstring key;
            if (!ParseString(key)) return false;
            SkipWhitespace();
            if (!Consume(':')) return false;
            SkipWhitespace();

            if (key == L"name") {
                if (!ParseString(characterName)) return false;
            } else if (key == L"styles") {
                if (!ParseStyles(styles)) return false;
            } else {
                if (!SkipValue()) return false;
            }

            SkipWhitespace();
            if (Consume(',')) {
                SkipWhitespace();
                continue;
            }
            if (Consume('}')) break;
            return false;
        }
        return true;
    }

    bool ParseStyles(std::vector<std::pair<int, std::wstring>>& styles) {
        SkipWhitespace();
        if (!Consume('[')) return false;
        SkipWhitespace();
        if (Consume(']')) return true;

        while (true) {
            int id = -1;
            std::wstring name;

            SkipWhitespace();
            if (!Consume('{')) return false;
            SkipWhitespace();
            if (!Consume('}')) {
                while (true) {
                    std::wstring key;
                    if (!ParseString(key)) return false;
                    SkipWhitespace();
                    if (!Consume(':')) return false;
                    SkipWhitespace();

                    if (key == L"id") {
                        if (!ParseInt(id)) return false;
                    } else if (key == L"name") {
                        if (!ParseString(name)) return false;
                    } else {
                        if (!SkipValue()) return false;
                    }

                    SkipWhitespace();
                    if (Consume(',')) {
                        SkipWhitespace();
                        continue;
                    }
                    if (Consume('}')) break;
                    return false;
                }
            }

            if (id >= 0) styles.emplace_back(id, std::move(name));

            SkipWhitespace();
            if (Consume(',')) {
                SkipWhitespace();
                continue;
            }
            if (Consume(']')) break;
            return false;
        }
        return true;
    }

    bool ParseString(std::wstring& result) {
        if (!Consume('"')) return false;

        std::string utf8;
        while (position_ < json_.size()) {
            unsigned char c = static_cast<unsigned char>(json_[position_++]);
            if (c == '"') {
                result = Utf8ToWide(utf8);
                return true;
            }
            if (c == '\\') {
                if (position_ >= json_.size()) return false;
                char escaped = json_[position_++];
                switch (escaped) {
                    case '"':  utf8.push_back('"'); break;
                    case '\\': utf8.push_back('\\'); break;
                    case '/':  utf8.push_back('/'); break;
                    case 'b':  utf8.push_back('\b'); break;
                    case 'f':  utf8.push_back('\f'); break;
                    case 'n':  utf8.push_back('\n'); break;
                    case 'r':  utf8.push_back('\r'); break;
                    case 't':  utf8.push_back('\t'); break;
                    case 'u': {
                        unsigned int codepoint = 0;
                        if (!ParseHex4(codepoint)) return false;
                        if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
                            size_t saved = position_;
                            if (position_ + 1 < json_.size() &&
                                json_[position_] == '\\' && json_[position_ + 1] == 'u') {
                                position_ += 2;
                                unsigned int low = 0;
                                if (ParseHex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
                                    codepoint = 0x10000 +
                                        ((codepoint - 0xD800) << 10) + (low - 0xDC00);
                                } else {
                                    position_ = saved;
                                }
                            }
                        }
                        AppendUtf8(utf8, codepoint);
                        break;
                    }
                    default:
                        return false;
                }
            } else {
                if (c < 0x20) return false;
                utf8.push_back(static_cast<char>(c));
            }
        }
        return false;
    }

    bool ParseInt(int& result) {
        SkipWhitespace();
        bool negative = false;
        if (Peek() == '-') {
            negative = true;
            ++position_;
        }
        if (Peek() < '0' || Peek() > '9') return false;

        long long value = 0;
        while (Peek() >= '0' && Peek() <= '9') {
            value = value * 10 + (json_[position_++] - '0');
            if (value > 0x7FFFFFFF) return false;
        }
        result = negative ? -static_cast<int>(value) : static_cast<int>(value);
        return true;
    }

    bool SkipValue() {
        SkipWhitespace();
        if (position_ >= json_.size()) return false;

        char c = json_[position_];
        if (c == '"') {
            std::wstring ignored;
            return ParseString(ignored);
        }
        if (c == '{') {
            ++position_;
            SkipWhitespace();
            if (Consume('}')) return true;
            while (true) {
                std::wstring key;
                if (!ParseString(key)) return false;
                SkipWhitespace();
                if (!Consume(':')) return false;
                SkipWhitespace();
                if (!SkipValue()) return false;
                SkipWhitespace();
                if (Consume(',')) {
                    SkipWhitespace();
                    continue;
                }
                if (Consume('}')) return true;
                return false;
            }
        }
        if (c == '[') {
            ++position_;
            SkipWhitespace();
            if (Consume(']')) return true;
            while (true) {
                if (!SkipValue()) return false;
                SkipWhitespace();
                if (Consume(',')) {
                    SkipWhitespace();
                    continue;
                }
                if (Consume(']')) return true;
                return false;
            }
        }
        if (Match("true")) return true;
        if (Match("false")) return true;
        if (Match("null")) return true;

        return SkipNumber();
    }

    bool SkipNumber() {
        if (position_ >= json_.size()) return false;
        bool any = false;
        while (position_ < json_.size()) {
            char c = json_[position_];
            if ((c >= '0' && c <= '9') || c == '-' || c == '+' ||
                c == '.' || c == 'e' || c == 'E') {
                any = true;
                ++position_;
            } else {
                break;
            }
        }
        return any;
    }

    bool ParseHex4(unsigned int& value) {
        value = 0;
        for (int i = 0; i < 4; ++i) {
            if (position_ >= json_.size()) return false;
            char c = json_[position_++];
            int digit = -1;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            if (digit < 0) return false;
            value = (value << 4) | static_cast<unsigned int>(digit);
        }
        return true;
    }

    static void AppendUtf8(std::string& output, unsigned int codepoint) {
        if (codepoint <= 0x7F) {
            output.push_back(static_cast<char>(codepoint));
        } else if (codepoint <= 0x7FF) {
            output.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
            output.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        } else if (codepoint <= 0xFFFF) {
            output.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
            output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
            output.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        } else {
            output.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
            output.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
            output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
            output.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        }
    }

    bool Consume(char c) {
        if (position_ < json_.size() && json_[position_] == c) {
            ++position_;
            return true;
        }
        return false;
    }

    bool Match(const char* text) {
        size_t length = std::strlen(text);
        if (json_.compare(position_, length, text) == 0) {
            position_ += length;
            return true;
        }
        return false;
    }

    char Peek() const {
        return position_ < json_.size() ? json_[position_] : '\0';
    }

    void SkipWhitespace() {
        while (position_ < json_.size()) {
            char c = json_[position_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++position_;
            } else {
                break;
            }
        }
    }

    const std::string& json_;
    size_t position_ = 0;
};

} // namespace

bool VoiceVoxProbePort(const std::wstring& baseUrl, int timeoutMs) {
    BaseUrl base;
    std::wstring error;
    if (!ParseBaseUrl(baseUrl, base, error)) return false;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;

    bool connected = false;
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    const std::string host = WideToUtf8(base.host);
    const std::string port = std::to_string(base.port);
    addrinfo* result = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &result) == 0 && result) {
        SOCKET sock = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
        if (sock != INVALID_SOCKET) {
            u_long nonBlocking = 1;
            ioctlsocket(sock, FIONBIO, &nonBlocking);

            int rc = connect(sock, result->ai_addr, static_cast<int>(result->ai_addrlen));
            if (rc == 0) {
                connected = true;
            } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
                fd_set writeSet;
                FD_ZERO(&writeSet);
                FD_SET(sock, &writeSet);
                int waitMs = timeoutMs > 0 ? timeoutMs : 300;
                timeval tv{};
                tv.tv_sec = waitMs / 1000;
                tv.tv_usec = (waitMs % 1000) * 1000;
                if (select(0, nullptr, &writeSet, nullptr, &tv) > 0) {
                    int soError = 0;
                    int soErrorLen = sizeof(soError);
                    if (getsockopt(sock, SOL_SOCKET, SO_ERROR,
                                   reinterpret_cast<char*>(&soError), &soErrorLen) == 0) {
                        connected = (soError == 0);
                    }
                }
            }
            closesocket(sock);
        }
        freeaddrinfo(result);
    }

    WSACleanup();
    return connected;
}

bool VoiceVoxGetVersion(const std::wstring& baseUrl, std::wstring& version,
                        std::wstring& error, int timeoutMs) {
    BaseUrl base;
    if (!ParseBaseUrl(baseUrl, base, error)) return false;

    std::vector<uint8_t> response;
    DWORD status = 0;
    if (!HttpRequest(base, L"GET", base.pathPrefix + L"/version", L"", {},
                     response, status, error, timeoutMs)) {
        return false;
    }

    std::string body(reinterpret_cast<const char*>(response.data()), response.size());
    version = Trim(Utf8ToWide(body));
    if (version.size() >= 2 && version.front() == L'"' && version.back() == L'"') {
        version = version.substr(1, version.size() - 2);
    }
    version = Trim(version);
    if (version.empty()) {
        error = L"VOICEVOXからバージョンが返されませんでした";
        return false;
    }
    return true;
}

bool VoiceVoxGetSpeakers(const std::wstring& baseUrl, std::vector<VoiceVoxStyle>& styles,
                         std::wstring& error, int timeoutMs) {
    BaseUrl base;
    if (!ParseBaseUrl(baseUrl, base, error)) return false;

    std::vector<uint8_t> response;
    DWORD status = 0;
    if (!HttpRequest(base, L"GET", base.pathPrefix + L"/speakers", L"", {},
                     response, status, error, timeoutMs)) {
        return false;
    }

    std::string body(reinterpret_cast<const char*>(response.data()), response.size());
    SpeakerJsonReader reader(body);
    if (!reader.Parse(styles)) {
        error = L"話者一覧のJSON解析に失敗しました (位置 " +
                std::to_wstring(reader.Position()) + L")";
        return false;
    }
    if (styles.empty()) {
        error = L"VOICEVOXから話者一覧が返されませんでした";
        return false;
    }
    return true;
}

bool VoiceVoxSynthesize(const std::wstring& baseUrl, int speakerId, const std::wstring& text,
                        std::vector<uint8_t>& wav, std::wstring& error, int timeoutMs,
                        float intonationScale) {
    BaseUrl base;
    if (!ParseBaseUrl(baseUrl, base, error)) return false;

    const std::wstring speaker = std::to_wstring(speakerId);
    const std::wstring queryPath =
        base.pathPrefix + L"/audio_query?text=" + UrlEncode(text) + L"&speaker=" + speaker;

    std::vector<uint8_t> queryJson;
    DWORD status = 0;
    if (!HttpRequest(base, L"POST", queryPath, L"application/x-www-form-urlencoded", {},
                     queryJson, status, error, timeoutMs)) {
        return false;
    }
    if (queryJson.empty()) {
        error = L"VOICEVOXのaudio_query応答が空です";
        return false;
    }

    if (intonationScale != 1.0f) {
        std::string queryText(reinterpret_cast<const char*>(queryJson.data()), queryJson.size());
        queryText = SetJsonNumberField(queryText, "\"intonationScale\"", intonationScale);
        queryJson.assign(queryText.begin(), queryText.end());
    }

    const std::wstring synthesisPath = base.pathPrefix + L"/synthesis?speaker=" + speaker;
    wav.clear();
    if (!HttpRequest(base, L"POST", synthesisPath, L"application/json", queryJson,
                     wav, status, error, timeoutMs)) {
        return false;
    }

    if (wav.size() < 12 ||
        std::memcmp(wav.data(), "RIFF", 4) != 0 ||
        std::memcmp(wav.data() + 8, "WAVE", 4) != 0) {
        error = L"VOICEVOXからWAVデータが返されませんでした";
        wav.clear();
        return false;
    }
    return true;
}
