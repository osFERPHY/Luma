#include "llm/groq_provider.h"
#include "tools/tools.h"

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
#include <regex>
#include <set>
#include <cmath>
#include <cwchar>
#include <algorithm>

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


// Build the function list from the same registry and permissions as the UI.
// The example argument objects give the known field names; values remain strings.
static std::string BuildGroqToolSchemas(std::set<std::string>& allowed)
{
    if (!Tools::Settings().enabled) return {};
    std::ostringstream out;
    bool firstTool = true;
    const std::regex field(R"field("([A-Za-z_][A-Za-z_0-9]*)"\s*:)field");
    for (const ToolInfo& tool : Tools::All()) {
        if (Tools::Settings().Get(tool.name) == ToolMode::Off) continue;
        allowed.insert(tool.name);
        if (!firstTool) out << ',';
        firstTool = false;
        out << "{\"type\":\"function\",\"function\":{\"name\":\"" << EscapeJson(tool.name)
            << "\",\"description\":\"" << EscapeJson(std::string(tool.description) + " Example arguments: " + tool.argsHint)
            << "\",\"parameters\":{\"type\":\"object\",\"properties\":{";
        std::set<std::string> keys;
        std::string hint(tool.argsHint);
        for (std::sregex_iterator it(hint.begin(), hint.end(), field), end; it != end; ++it)
            keys.insert((*it)[1].str());
        if (std::string(tool.name) == "youtube_search_video") keys.insert("next");
        bool firstKey = true;
        for (const auto& key : keys) {
            if (!firstKey) out << ',';
            firstKey = false;
            out << "\"" << EscapeJson(key) << "\":{\"type\":\"string\"}";
        }
        out << "}}}}";
    }
    return out.str();
}

// Convert exactly one genuine native tool call into Luma's normal tool format.
// Malformed, unknown, or multiple calls are rejected, never executed.
static bool ReadGroqResponse(const std::string& response, const std::set<std::string>& allowed,
                             std::string& output, std::string& error)
{
    JV root; JsonParser parser(response);
    if (!parser.Value(root, 0)) { error = "Groq: некоректний формат відповіді."; return false; }
    parser.Ws();
    if (parser.i != response.size()) { error = "Groq: некоректний формат відповіді."; return false; }
    const JV* choices = root.Get("choices");
    if (!choices || choices->type != JV::Arr || choices->items.empty()) { error = "Groq: порожня відповідь."; return false; }
    const JV* message = choices->items[0].Get("message");
    if (!message || message->type != JV::Obj) { error = "Groq: повідомлення не знайдено."; return false; }
    const JV* calls = message->Get("tool_calls");
    if (calls && calls->type == JV::Arr && !calls->items.empty()) {
        if (calls->items.size() != 1) { error = "Groq повернув кілька одночасних дій; їх не виконано."; return false; }
        const JV* function = calls->items[0].Get("function");
        const JV* name = function ? function->Get("name") : nullptr;
        const JV* args = function ? function->Get("arguments") : nullptr;
        if (!name || name->type != JV::Str || !allowed.count(name->s) || !args || args->type != JV::Str || args->s.size() > 16000) {
            error = "Groq повернув невідомий або некоректний виклик; дію не виконано."; return false;
        }
        JV argObj; JsonParser argParser(args->s);
        if (!argParser.Value(argObj, 0) || argObj.type != JV::Obj) { error = "Groq повернув некоректні параметри; дію не виконано."; return false; }
        argParser.Ws();
        if (argParser.i != args->s.size()) { error = "Groq повернув некоректні параметри; дію не виконано."; return false; }
        output = "{\"tool\":\"" + EscapeJson(name->s) + "\",\"args\":" + args->s + "}";
        return true;
    }
    if (calls && calls->type != JV::Arr && calls->type != JV::Null) { error = "Groq повернув некоректний виклик."; return false; }
    const JV* content = message->Get("content");
    if (!content || content->type != JV::Str || content->s.empty()) { error = "Groq: порожня відповідь."; return false; }
    output = content->s;
    return true;
}

// A single bounded retry is safe only when no text, refusal, or tool call was returned.
// Never interpret reasoning or refusal text as an action.
static bool RetryableEmptyGroqResponse(const std::string& response)
{
    JV root; JsonParser parser(response);
    if (!parser.Value(root, 0)) return false;
    parser.Ws(); if (parser.i != response.size()) return false;
    const JV* choices = root.Get("choices");
    if (!choices || choices->type != JV::Arr) return false;
    if (choices->items.empty()) return true;
    const JV& choice = choices->items[0];
    const JV* finish = choice.Get("finish_reason");
    if (finish && finish->type == JV::Str && finish->s != "stop" && finish->s != "length") return false;
    const JV* message = choice.Get("message");
    if (!message || message->type != JV::Obj) return false;
    const JV* refusal = message->Get("refusal");
    if (refusal && refusal->type == JV::Str && !refusal->s.empty()) return false;
    const JV* calls = message->Get("tool_calls");
    if (calls && calls->type != JV::Null && (calls->type != JV::Arr || !calls->items.empty())) return false;
    const JV* content = message->Get("content");
    return !content || content->type == JV::Null || (content->type == JV::Str && content->s.empty());
}

// Groq rejected the generated call before Luma could execute any action.
// Do not execute failed_generation: ask the model to regenerate at most once.
static bool IsRejectedGroqToolCall(const std::string& response)
{
    JV root; JsonParser parser(response);
    if (!parser.Value(root, 0)) return false;
    parser.Ws();
    if (parser.i != response.size()) return false;
    const JV* error = root.Get("error");
    const JV* code = error ? error->Get("code") : nullptr;
    return code && code->type == JV::Str && code->s == "tool_use_failed";
}

struct GroqProvider::Impl
{
    std::string apiKey;
    std::atomic<bool> loaded{ false };
    std::atomic<bool> cancel{ false };
    std::atomic<bool> waitingForLimit{ false };
    std::thread worker;

    ~Impl() {
        cancel = true;
        if (worker.joinable()) worker.join();
    }
};

GroqProvider::GroqProvider() : m_impl(new Impl()) {}
GroqProvider::~GroqProvider() { delete m_impl; }

bool GroqProvider::IsLoaded() const { return m_impl->loaded; }
bool GroqProvider::IsWaitingForLimit() const { return m_impl->waitingForLimit; }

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

// Parse Groq's retry duration (e.g. 120ms, 2.9s, 1m5s, 1h).
// A negative result means the server did not supply a usable delay.
static double ParseRetryAfterSeconds(const std::string& body)
{
    const std::string key = "try again in ";
    size_t pos = body.find(key);
    if (pos == std::string::npos) return -1.0;
    pos += key.size();
    double total = 0.0;
    bool any = false;
    while (pos < body.size()) {
        if (body[pos] < '0' || body[pos] > '9') break;
        size_t used = 0;
        double v = 0.0;
        try { v = std::stod(body.substr(pos, 32), &used); } catch (...) { break; }
        if (!used || !std::isfinite(v) || v < 0) break;
        pos += used;
        double multiplier = 0.0;
        if (body.compare(pos, 2, "ms") == 0) { multiplier = 0.001; pos += 2; }
        else if (pos < body.size() && body[pos] == 's') { multiplier = 1; ++pos; }
        else if (pos < body.size() && body[pos] == 'm') { multiplier = 60; ++pos; }
        else if (pos < body.size() && body[pos] == 'h') { multiplier = 3600; ++pos; }
        else if (pos < body.size() && body[pos] == 'd') { multiplier = 86400; ++pos; }
        else break;
        total += v * multiplier;
        if (!std::isfinite(total) || total > 31536000.0) return 31536000.0;
        any = true;
    }
    return any ? total : -1.0;
}

static double RetryDelay(double headerSeconds, const std::string& body)
{
    const double fromBody = ParseRetryAfterSeconds(body);
    return std::max(headerSeconds, fromBody);
}

static std::string GroqLimitError(double wait)
{
    std::string result = "Groq: HTTP 429 — досягнуто ліміту або квоти.";
    if (wait >= 0.0 && wait < 31536000.0)
        result += " Повтори приблизно через " + std::to_string((long long)std::ceil(wait)) + " с.";
    else
        result += " Перевір ліміти у Groq Console та повтори пізніше.";
    return result;
}

// Один HTTP-запит до Groq. Повертає false лише при мережевій помилці (тоді netError заповнений).
static bool SendGroqRequest(const std::wstring& wApiKey, const std::string& payload,
                            std::string& response, DWORD& statusCode, std::string& netError, double& retryAfterSeconds)
{
    response.clear();
    statusCode = 0;
    retryAfterSeconds = -1.0;
    netError.clear();

    HINTERNET hSession = WinHttpOpen(L"Luma/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { netError = "WinHttpOpen failed."; return false; }
    // Bound network inactivity so an unresponsive connection does not wait indefinitely.
    WinHttpSetTimeouts(hSession, 5000, 5000, 10000, 12000);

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
        if (statusCode == 429) {
            wchar_t value[128] = {};
            DWORD bytes = sizeof(value);
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CUSTOM, L"Retry-After", value, &bytes, WINHTTP_NO_HEADER_INDEX)) {
                wchar_t* end = nullptr;
                const double seconds = std::wcstod(value, &end);
                while (end && (*end == L' ' || *end == L'\t')) ++end;
                if (end != value && end && *end == L'\0' && std::isfinite(seconds) && seconds >= 0.0)
                    retryAfterSeconds = std::min(seconds, 31536000.0);
            }
        }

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
                                 std::function<void(bool, const std::string&)> onDone,
                                 bool useSmallModel)
{
    if (!m_impl->loaded) return false;

    if (m_impl->worker.joinable()) {
        m_impl->cancel = true;
        m_impl->worker.join();
    }

    std::set<std::string> allowedTools;
    const std::string toolSchemas = BuildGroqToolSchemas(allowedTools);
    m_impl->cancel = false;
    m_impl->worker = std::thread([this, history, onToken, onDone, allowedTools, toolSchemas, useSmallModel]()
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
        payload << "{\"model\": \"" << (useSmallModel ? "openai/gpt-oss-20b" : "openai/gpt-oss-120b")
                << "\", \"messages\": [" << messages.str()
                << "], \"temperature\": 0.5, \"reasoning_effort\": \"low\", \"max_completion_tokens\": 768, \"stream\": false";
        if (!toolSchemas.empty())
            payload << ", \"tools\": [" << toolSchemas << "], \"tool_choice\": \"auto\", \"parallel_tool_calls\": false";
        payload << "}";

        const std::string payloadStr = payload.str();
        std::string attemptPayload = payloadStr;
        const std::wstring wApiKey(m_impl->apiKey.begin(), m_impl->apiKey.end());

        // Ліміт токенів/хв (HTTP 429) — не помилка користувача: чекаємо вказаний час і повторюємо.
        constexpr int    kMaxAttempts  = 2;
        constexpr double kMaxWaitSecs  = 60.0;

        std::string response, netError;
        DWORD statusCode = 0;
        bool  netOk = false;
        double retryAfterSeconds = -1.0;
        int attemptsMade = 0;

        for (int attempt = 1; attempt <= kMaxAttempts; ++attempt)
        {
            ++attemptsMade;
            netOk = SendGroqRequest(wApiKey, attemptPayload, response, statusCode, netError, retryAfterSeconds);
            if (m_impl->cancel) { if (onDone) onDone(true, ""); return; }

            if (netOk && statusCode == 400 && attempt < kMaxAttempts && IsRejectedGroqToolCall(response)) {
                // Only the model call is retried. Failed tool arguments are
                // never interpreted or executed. Share the same retry budget.
                const std::string marker = "], \"temperature\":";
                const size_t pos = attemptPayload.find(marker);
                if (pos == std::string::npos) break;
                attemptPayload.insert(pos, ", {\"role\":\"user\",\"content\":\"The previous tool call was rejected and no action was executed. Call an available function directly with its specified arguments. Do not call json or wrap the call in tool/args.\"}");
                continue;
            }
            if (!(netOk && statusCode == 429) || attempt == kMaxAttempts) break;

            double wait = RetryDelay(retryAfterSeconds, response);
            if (wait < 0.0) wait = 5.0; // No server delay: one conservative retry.
            if (wait > kMaxWaitSecs) break; // Daily or long quota: report it instead.
            wait += 0.3; // Avoid retrying just before the reset.
            m_impl->waitingForLimit = true;
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds((long long)(wait * 1000.0));
            while (std::chrono::steady_clock::now() < until)
            {
                if (m_impl->cancel) {
                    m_impl->waitingForLimit = false;
                    if (onDone) onDone(true, "");
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            m_impl->waitingForLimit = false;
        }

        if (!netOk) { if (onDone) onDone(false, netError); return; }
        if (statusCode == 429)
        {
            if (onDone) onDone(false, GroqLimitError(RetryDelay(retryAfterSeconds, response)));
            return;
        }
        if (statusCode == 400 && IsRejectedGroqToolCall(response)) {
            if (onDone) onDone(false, "Groq не зміг сформувати дію. Дію не виконано; спробуй повторити команду або обери іншу модель.");
            return;
        }
        if (statusCode != 200) { if (onDone) onDone(false, "API Error (HTTP " + std::to_string(statusCode) + "): " + response); return; }

        std::string text, parseError;
        bool parsed = ReadGroqResponse(response, allowedTools, text, parseError);
        // HTTP 200 can still contain no answer. Retry once within the same
        // two-request budget, but never retry a refusal or a malformed tool call.
        if (!parsed && attemptsMade < kMaxAttempts && RetryableEmptyGroqResponse(response)) {
            ++attemptsMade;
            netOk = SendGroqRequest(wApiKey, attemptPayload, response, statusCode, netError, retryAfterSeconds);
            if (m_impl->cancel) { if (onDone) onDone(true, ""); return; }
            if (!netOk) { if (onDone) onDone(false, netError); return; }
            if (statusCode == 429) {
                if (onDone) onDone(false, GroqLimitError(RetryDelay(retryAfterSeconds, response)));
                return;
            }
            if (statusCode != 200) { if (onDone) onDone(false, "API Error (HTTP " + std::to_string(statusCode) + "): " + response); return; }
            text.clear(); parseError.clear();
            parsed = ReadGroqResponse(response, allowedTools, text, parseError);
        }
        if (!parsed) {
            if (parseError == "Groq: порожня відповідь.")
                parseError = "Groq не повернув текст або дію. Наступний крок не виконано. Спробуйте іншу модель або повторіть пізніше.";
            if (onDone) onDone(false, parseError);
            return;
        }

        if (onToken) onToken(text);
        if (onDone) onDone(true, "");
    });

    return true;
}