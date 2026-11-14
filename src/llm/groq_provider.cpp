#include "llm/groq_provider.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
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
    for (char c : s) {
        switch (c) {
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

// Універсальний парсер з підтримкою \uXXXX
static std::string ExtractGroqText(const std::string& json)
{
    std::vector<std::string> keys = {"\"content\":", "\"reasoning\":"};

    for (const auto& key : keys) {
        size_t pos = json.find(key);
        if (pos == std::string::npos) continue;
        pos += key.length();

        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\r' || json[pos] == '\n')) pos++;

        if (pos >= json.size() || json[pos] != '"') continue;
        pos++;

        std::string result;
        bool escaped = false;
        for (size_t i = pos; i < json.size(); ++i) {
            char c = json[i];
            if (escaped) {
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
        if (!result.empty()) return result;
    }
    return "";
}

struct GroqProvider::Impl
{
    std::string apiKey;
    std::atomic<bool> loaded{ false };
    std::atomic<bool> cancel{ false };
    std::thread worker;

    ~Impl() {
        cancel = true;
        if (worker.joinable()) worker.join();
    }
};

GroqProvider::GroqProvider() : m_impl(new Impl()) {}
GroqProvider::~GroqProvider() { delete m_impl; }

bool GroqProvider::IsLoaded() const { return m_impl->loaded; }

bool GroqProvider::Load(const std::string& apiKey)
{
    if (apiKey.empty()) return false;
    m_impl->apiKey = apiKey;
    m_impl->loaded = true;
    return true;
}

void GroqProvider::Cancel()
{
    m_impl->cancel = true;
}

// Скільки чекати до повтору: парсимо "Please try again in 2.91s" / "120ms" / "1m5.2s".
static double ParseRetryAfterSeconds(const std::string& body)
{
    const std::string key = "try again in ";
    size_t pos = body.find(key);
    if (pos == std::string::npos) return 3.0;
    pos += key.size();

    double total = 0.0;
    bool any = false;
    while (pos < body.size())
    {
        size_t used = 0;
        double v = 0.0;
        try { v = std::stod(body.substr(pos, 16), &used); } catch (...) { break; }
        if (used == 0) break;
        pos += used;

        if (pos + 1 < body.size() && body[pos] == 'm' && body[pos + 1] == 's') { total += v / 1000.0; pos += 2; any = true; }
        else if (pos < body.size() && body[pos] == 'm')                        { total += v * 60.0;   pos += 1; any = true; }
        else if (pos < body.size() && body[pos] == 's')                        { total += v;          pos += 1; any = true; }
        else break;
    }
    return any ? total : 3.0;
}

// Один HTTP-запит до Groq. Повертає false лише при мережевій помилці (тоді netError заповнений).
static bool SendGroqRequest(const std::wstring& wApiKey, const std::string& payload,
                            std::string& response, DWORD& statusCode, std::string& netError)
{
    response.clear();
    statusCode = 0;

    HINTERNET hSession = WinHttpOpen(L"Luma/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { netError = "WinHttpOpen failed."; return false; }

    HINTERNET hConnect = WinHttpConnect(hSession, L"api.groq.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); netError = "WinHttpConnect failed."; return false; }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", L"/openai/v1/chat/completions", NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hRequest) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); netError = "WinHttpOpenRequest failed."; return false; }

    std::wstring headers = L"Content-Type: application/json\r\nAuthorization: Bearer " + wApiKey + L"\r\n";
    WinHttpAddRequestHeaders(hRequest, headers.c_str(), -1L, WINHTTP_ADDREQ_FLAG_ADD);

    BOOL ok = WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, (LPVOID)payload.c_str(), (DWORD)payload.length(), (DWORD)payload.length(), 0);
    if (ok) ok = WinHttpReceiveResponse(hRequest, NULL);

    if (ok)
    {
        DWORD statusCodeSize = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusCodeSize, WINHTTP_NO_HEADER_INDEX);

        DWORD dwSize = 0;
        DWORD dwDownloaded = 0;
        do {
            dwSize = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &dwSize)) break;
            if (dwSize == 0) break;
            std::string chunk(dwSize, '\0');
            if (WinHttpReadData(hRequest, &chunk[0], dwSize, &dwDownloaded))
                response.append(chunk.data(), dwDownloaded);
        } while (dwSize > 0);
    }
    else netError = "HTTP Request failed.";

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok != FALSE;
}

bool GroqProvider::GenerateAsync(const std::vector<Message>& history,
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
        std::stringstream messages;
        bool first = true;

        for (const Message& m : history)
        {
            if (m.role == "notice") continue;
            if (!first) messages << ",";
            first = false;

            std::string role = (m.role == "tool") ? "user" : m.role;
            std::string content = (m.role == "tool") ? ("Tool result: " + m.content) : m.content;

            messages << "{\"role\": \"" << role << "\", \"content\": \"" << EscapeJson(content) << "\"}";
        }

        // reasoning_effort=low і обмеження відповіді — менше токенів у хвилину (TPM) і швидше.
        std::stringstream payload;
        payload << "{\"model\": \"openai/gpt-oss-120b\", \"messages\": [" << messages.str()
                << "], \"temperature\": 0.7, \"reasoning_effort\": \"low\", \"max_completion_tokens\": 1024, \"stream\": false}";

        const std::string payloadStr = payload.str();
        const std::wstring wApiKey(m_impl->apiKey.begin(), m_impl->apiKey.end());

        // Ліміт токенів/хв (HTTP 429) — не помилка користувача: чекаємо вказаний час і повторюємо.
        constexpr int    kMaxAttempts  = 4;
        constexpr double kMaxWaitSecs  = 20.0;

        std::string response, netError;
        DWORD statusCode = 0;
        bool  netOk = false;

        for (int attempt = 1; attempt <= kMaxAttempts; ++attempt)
        {
            netOk = SendGroqRequest(wApiKey, payloadStr, response, statusCode, netError);
            if (m_impl->cancel) { if (onDone) onDone(true, ""); return; }

            if (!(netOk && statusCode == 429) || attempt == kMaxAttempts) break;

            double wait = ParseRetryAfterSeconds(response) + 0.3;
            if (wait > kMaxWaitSecs) break;   // довго чекати немає сенсу — покажемо помилку

            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds((long long)(wait * 1000.0));
            while (std::chrono::steady_clock::now() < until)
            {
                if (m_impl->cancel) { if (onDone) onDone(true, ""); return; }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }

        if (!netOk) { if (onDone) onDone(false, netError); return; }
        if (statusCode == 429)
        {
            if (onDone) onDone(false, "Groq: перевищено ліміт токенів за хвилину. Спробуйте ще раз за кілька секунд.");
            return;
        }
        if (statusCode != 200) { if (onDone) onDone(false, "API Error (HTTP " + std::to_string(statusCode) + "): " + response); return; }

        std::string text = ExtractGroqText(response);
        if (text.empty()) {
            if (onDone) onDone(false, "Empty response. JSON: " + response.substr(0, 100));
            return;
        }

        if (onToken) onToken(text);
        if (onDone) onDone(true, "");
    });

    return true;
}