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
        default:   out += c;      break;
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

static std::string ExtractResponseText(const std::string& json)
{
    const std::string key = "\"text\": \"";
    size_t pos = json.find(key);
    if (pos == std::string::npos) return "";
    pos += key.length();

    std::string result;
    bool escaped = false;
    for (size_t i = pos; i < json.size(); ++i)
    {
        char c = json[i];
        if (escaped)
        {
            if (c == 'n') result += '\n';
            else if (c == 't') result += '\t';
            else if (c == 'r') result += '\r';
            else if (c == 'u') {
                if (i + 4 < json.size()) {
                    std::string hex = json.substr(i + 1, 4);
                    i += 4;
                    try {
                        unsigned cp = std::stoul(hex, nullptr, 16);
                        AppendUtf8(result, cp);
                    } catch (...) {}
                }
            }
            else result += c;
            escaped = false;
        }
        else if (c == '\\') escaped = true;
        else if (c == '"') break;
        else result += c;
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