#include "llm/gemini_provider.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <sstream>
#include <string>
#include <vector>
#include <chrono>
#include <stdexcept>

#pragma comment(lib, "winhttp.lib")

static std::string EscapeJson(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s)
    {
        switch (c)
        {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                static const char hex[] = "0123456789abcdef";
                unsigned char u = static_cast<unsigned char>(c);
                out += "\\u00"; out += hex[u >> 4]; out += hex[u & 15];
            } else out += c;
            break;
        }
    }
    return out;
}

static void AppendUtf8(std::string& out, unsigned cp)
{
    if (cp < 0x80) out += (char)cp;
    else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
    else { out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
}

    struct JV
    {
        enum Type { Null, Bool, Num, Str, Obj, Arr } type = Null;
        std::string     s;
        std::vector<std::string> keys;
        std::vector<JV> items;

        const JV* Get(const char* key) const
        {
            if (type != Obj) return nullptr;
            for (size_t i = 0; i < keys.size(); ++i)
                if (keys[i] == key) return &items[i];
            return nullptr;
        }
    };

    struct JsonParser
    {
        const std::string& src;
        size_t i = 0;

        explicit JsonParser(const std::string& s) : src(s) {}

        void Ws() { while (i < src.size() && (src[i] == ' ' || src[i] == '\t' || src[i] == '\r' || src[i] == '\n')) ++i; }

        bool Lit(const char* word)
        {
            const size_t n = std::char_traits<char>::length(word);
            if (src.compare(i, n, word) != 0) return false;
            i += n;
            return true;
        }

        bool Hex4(unsigned& v)
        {
            if (i + 4 > src.size()) return false;
            v = 0;
            for (int k = 0; k < 4; ++k)
            {
                const char c = src[i + k];
                v <<= 4;
                if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
                else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
                else return false;
            }
            i += 4;
            return true;
        }

        bool String(std::string& out)
        {
            if (i >= src.size() || src[i] != '"') return false;
            ++i;
            while (i < src.size())
            {
                char c = src[i++];
                if (c == '"') return true;
                if (c != '\\') { out += c; continue; }
                if (i >= src.size()) return false;
                c = src[i++];
                switch (c)
                {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u':
                {
                    unsigned cp;
                    if (!Hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && src.compare(i, 2, "\\u") == 0)
                    {
                        const size_t save = i;
                        i += 2;
                        unsigned lo;
                        if (Hex4(lo) && lo >= 0xDC00 && lo < 0xE000)
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else
                            i = save;
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default: return false;
                }
            }
            return false;
        }

        bool Value(JV& v, int depth)
        {
            if (depth > 12) return false;
            Ws();
            if (i >= src.size()) return false;
            const char c = src[i];

            if (c == '"') { v.type = JV::Str; return String(v.s); }

            if (c == '{')
            {
                v.type = JV::Obj;
                ++i; Ws();
                if (i < src.size() && src[i] == '}') { ++i; return true; }
                for (;;)
                {
                    Ws();
                    std::string key;
                    if (!String(key)) return false;
                    Ws();
                    if (i >= src.size() || src[i] != ':') return false;
                    ++i;
                    JV child;
                    if (!Value(child, depth + 1)) return false;
                    v.keys.push_back(std::move(key));
                    v.items.push_back(std::move(child));
                    Ws();
                    if (i < src.size() && src[i] == ',') { ++i; continue; }
                    if (i < src.size() && src[i] == '}') { ++i; return true; }
                    return false;
                }
            }

            if (c == '[')
            {
                v.type = JV::Arr;
                ++i; Ws();
                if (i < src.size() && src[i] == ']') { ++i; return true; }
                for (;;)
                {
                    JV child;
                    if (!Value(child, depth + 1)) return false;
                    v.items.push_back(std::move(child));
                    Ws();
                    if (i < src.size() && src[i] == ',') { ++i; continue; }
                    if (i < src.size() && src[i] == ']') { ++i; return true; }
                    return false;
                }
            }

            if (Lit("true"))  { v.type = JV::Bool; v.s = "true";  return true; }
            if (Lit("false")) { v.type = JV::Bool; v.s = "false"; return true; }
            if (Lit("null"))  { v.type = JV::Null; return true; }

            const size_t start = i;
            while (i < src.size() && std::string("+-0123456789.eE").find(src[i]) != std::string::npos) ++i;
            if (i == start) return false;
            v.type = JV::Num;
            v.s = src.substr(start, i - start);
            return true;
        }
    };


static std::string ExtractResponseText(const std::string& json)
{
    JV root; JsonParser parser(json);
    if (!parser.Value(root, 0)) return {};
    parser.Ws(); if (parser.i != json.size()) return {};
    const JV* candidates = root.Get("candidates");
    if (!candidates || candidates->type != JV::Arr || candidates->items.empty()) return {};
    const JV* content = candidates->items[0].Get("content");
    const JV* parts = content ? content->Get("parts") : nullptr;
    if (!parts || parts->type != JV::Arr) return {};
    std::string result;
    for (const JV& part : parts->items) {
        const JV* thought = part.Get("thought");
        if (thought && thought->type == JV::Bool && thought->s == "true") continue;
        const JV* text = part.Get("text");
        if (text && text->type == JV::Str) result += text->s;
    }
    return result;
}

struct GeminiProvider::Impl
{
    std::string apiKey;
    std::atomic<bool> loaded{ false };
    std::atomic<bool> cancel{ false };
    std::thread worker;

    ~Impl()
    {
        cancel = true;
        if (worker.joinable()) worker.join();
    }
};

GeminiProvider::GeminiProvider() : m_impl(new Impl()) {}
GeminiProvider::~GeminiProvider() { delete m_impl; }

bool GeminiProvider::IsLoaded() const { return m_impl->loaded; }

bool GeminiProvider::Load(const std::string& apiKey)
{
    if (apiKey.empty()) return false;
    m_impl->apiKey = apiKey;
    m_impl->loaded = true;
    return true;
}

void GeminiProvider::Cancel()
{
    m_impl->cancel = true;
}

static bool SendRequestToModel(
    const std::wstring& modelName,
    const std::wstring& wApiKey,
    const std::string& payloadStr,
    std::string& outResponse,
    DWORD& outStatusCode)
{
    std::wstring urlPath = L"/v1beta/models/" + modelName + L":generateContent";

    HINTERNET hSession = WinHttpOpen(L"Luma/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { outStatusCode = 0; return false; }
    WinHttpSetTimeouts(hSession, 5000, 5000, 10000, 12000);

    HINTERNET hConnect = WinHttpConnect(hSession, L"generativelanguage.googleapis.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); outStatusCode = 0; return false; }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", urlPath.c_str(), NULL,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hRequest) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); outStatusCode = 0; return false; }

    std::wstring headers = L"Content-Type: application/json\r\nx-goog-api-key: " + wApiKey + L"\r\n";
    WinHttpAddRequestHeaders(hRequest, headers.c_str(), -1L, WINHTTP_ADDREQ_FLAG_ADD);

    BOOL bResults = WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                       (LPVOID)payloadStr.c_str(), (DWORD)payloadStr.length(),
                                       (DWORD)payloadStr.length(), 0);

    if (bResults) bResults = WinHttpReceiveResponse(hRequest, NULL);

    outResponse.clear();
    outStatusCode = 0;

    if (bResults)
    {
        DWORD statusCodeSize = sizeof(outStatusCode);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &outStatusCode, &statusCodeSize, WINHTTP_NO_HEADER_INDEX);

        DWORD dwSize = 0;
        DWORD dwDownloaded = 0;
        do
        {
            dwSize = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &dwSize)) break;
            if (dwSize == 0) break;
            char* pszOutBuffer = new char[dwSize + 1];
            if (WinHttpReadData(hRequest, (LPVOID)pszOutBuffer, dwSize, &dwDownloaded))
            {
                pszOutBuffer[dwDownloaded] = '\0';
                outResponse.append(pszOutBuffer, dwDownloaded);
            }
            delete[] pszOutBuffer;
        } while (dwSize > 0);
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    return bResults;
}

bool GeminiProvider::GenerateAsync(const std::vector<Message>& history,
                                   std::function<void(const std::string&)> onToken,
                                   std::function<void(bool, const std::string&)> onDone)
{
    if (!m_impl->loaded) return false;

    if (m_impl->worker.joinable()) {
        m_impl->cancel = true;
        m_impl->worker.join();
    }

    m_impl->cancel = false;
    m_impl->worker = std::thread([this, history, onToken, onDone]()
    {
        std::string systemPrompt;
        std::stringstream contents;
        bool first = true;

        for (const Message& m : history)
        {
            if (m.role == "system") { systemPrompt = m.content; continue; }
            if (m.role == "notice") continue;

            if (!first) contents << ",";
            first = false;

            std::string role = (m.role == "assistant") ? "model" : "user";
            std::string content = (m.role == "tool") ? ("Tool result: " + m.content) : m.content;
            contents << "{\"role\": \"" << role << "\", \"parts\": [{\"text\": \"" << EscapeJson(content) << "\"}]}";
        }

        std::stringstream payload;
        payload << "{\"contents\": [" << contents.str() << "]";
        if (!systemPrompt.empty())
            payload << ", \"systemInstruction\": {\"parts\": [{\"text\": \"" << EscapeJson(systemPrompt) << "\"}]}";
        payload << "}";

        std::string payloadStr = payload.str();
        std::wstring wApiKey(m_impl->apiKey.begin(), m_impl->apiKey.end());

        std::vector<std::wstring> modelsToTry = {
            L"gemini-3.8-flash",
            L"gemini-flash-latest"
        };

        std::string lastError;
        std::string finalResponse;
        bool success = false;

        for (const auto& modelName : modelsToTry)
        {
            if (m_impl->cancel) break;

            for (int attempt = 1; attempt <= 2; ++attempt)
            {
                if (m_impl->cancel) break;

                std::string response;
                DWORD statusCode = 0;
                bool ok = SendRequestToModel(modelName, wApiKey, payloadStr, response, statusCode);

                if (m_impl->cancel) break;

                if (ok && statusCode == 200)
                {
                    finalResponse = response;
                    success = true;
                    break;
                }

                if (ok && (statusCode == 503 || statusCode == 429)) {
                    lastError = "HTTP " + std::to_string(statusCode) + ": " + response;
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    continue;
                } else {
                    lastError = "HTTP " + std::to_string(statusCode) + ": " + response;
                    break;
                }
            }
            if (success) break;
        }

        if (m_impl->cancel) { if (onDone) onDone(true, ""); return; }

        if (!success) {
            if (onDone) onDone(false, lastError);
            return;
        }

        std::string text = ExtractResponseText(finalResponse);
        if (text.empty()) {
            if (onDone) onDone(false, "Empty response from Gemini.");
            return;
        }

        if (onToken) onToken(text);
        if (onDone) onDone(true, "");
    });

    return true;
}