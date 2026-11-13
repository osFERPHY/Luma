#include "tts.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#include <mmsystem.h>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

// Озвучення через локальний сервер holos-tts-core (http://127.0.0.1:8004).
// Ендпоінт: POST /v1/audio/speech  ->  WAV.

namespace {
    constexpr INTERNET_PORT kPort = 8004;

    std::atomic<unsigned> g_gen{0};
    std::mutex            g_playMutex;

    void Log(const std::string& s) { OutputDebugStringA(("TTS: " + s + "\n").c_str()); }

    std::string EscapeJson(const std::string& s)
    {
        std::string o;
        o.reserve(s.size() + 16);
        for (unsigned char c : s)
        {
            switch (c)
            {
                case '"':  o += "\\\""; break;
                case '\\': o += "\\\\"; break;
                case '\n': o += "\\n";  break;
                case '\r': o += "\\r";  break;
                case '\t': o += "\\t";  break;
                default:
                    if (c < 0x20)
                    {
                        char b[8];
                        std::snprintf(b, sizeof(b), "\\u%04x", c);
                        o += b;
                    }
                    else o += static_cast<char>(c);
            }
        }
        return o;
    }

    // Прибирає те, що не варто озвучувати: код, markdown, посилання, емодзі.
    std::string CleanForSpeech(const std::string& in)
    {
        std::string out;
        bool inCode = false;
        for (size_t i = 0; i < in.size(); )
        {
            const unsigned char c = static_cast<unsigned char>(in[i]);

            if (in.compare(i, 3, "```") == 0) { inCode = !inCode; i += 3; continue; }
            if (inCode) { ++i; continue; }

            if (in.compare(i, 4, "http") == 0)               // посилання
            {
                while (i < in.size() && !std::isspace(static_cast<unsigned char>(in[i]))) ++i;
                continue;
            }
            if (c >= 0xF0) { i += 4; continue; }               // емодзі (4 байти)
            if (c == 0xE2 && i + 2 < in.size() &&
                static_cast<unsigned char>(in[i + 1]) >= 0x98 &&
                static_cast<unsigned char>(in[i + 1]) <= 0x9E) { i += 3; continue; }   // ✨ ☀ тощо
            if (c == 0xEF && i + 2 < in.size() &&
                static_cast<unsigned char>(in[i + 1]) == 0xB8) { i += 3; continue; }   // селектор емодзі

            if (c == '*' || c == '#' || c == '`' || c == '_' || c == '>' || c == '|') { ++i; continue; }
            if (c == '\n' || c == '\r' || c == '\t') { out += ' '; ++i; continue; }

            out += static_cast<char>(c);
            ++i;
        }

        // згортаємо подвійні пробіли
        std::string res;
        for (char ch : out)
            if (!(ch == ' ' && !res.empty() && res.back() == ' ')) res += ch;
        while (!res.empty() && res.back() == ' ') res.pop_back();
        while (!res.empty() && res.front() == ' ') res.erase(res.begin());
        return res;
    }

    // Обрізає до maxBytes, не розрізаючи багатобайтовий UTF-8 символ.
    std::string TruncateUtf8(const std::string& s, size_t maxBytes)
    {
        if (s.size() <= maxBytes) return s;
        size_t n = maxBytes;
        while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
        return s.substr(0, n);
    }

    bool PostJson(const wchar_t* path, const std::string& body, std::string& out, DWORD& status)
    {
        out.clear();
        status = 0;

        // Робимо 5 спроб достукатися до сервера
        for (int attempt = 1; attempt <= 5; ++attempt)
        {
            HINTERNET s = WinHttpOpen(L"Luma/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (!s) return false;

            WinHttpSetTimeouts(s, 2000, 2000, 10000, 90000);

            HINTERNET c = WinHttpConnect(s, L"127.0.0.1", kPort, 0);
            HINTERNET r = c ? WinHttpOpenRequest(c, L"POST", path, nullptr, WINHTTP_NO_REFERER,
                                                 WINHTTP_DEFAULT_ACCEPT_TYPES, 0) : nullptr;
            bool ok = false;

            if (r)
            {
                const wchar_t* h = L"Content-Type: application/json\r\n";
                WinHttpAddRequestHeaders(r, h, static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD);

                ok = WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                        (LPVOID)body.data(), static_cast<DWORD>(body.size()),
                                        static_cast<DWORD>(body.size()), 0)
                     && WinHttpReceiveResponse(r, nullptr);

                if (ok)
                {
                    DWORD sz = sizeof(status);
                    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
                    for (;;)
                    {
                        DWORD avail = 0;
                        if (!WinHttpQueryDataAvailable(r, &avail) || avail == 0) break;
                        std::string chunk(avail, '\0');
                        DWORD got = 0;
                        if (!WinHttpReadData(r, &chunk[0], avail, &got) || got == 0) break;
                        out.append(chunk.data(), got);
                    }
                    break; // Успіх, виходимо з циклу
                }
            }

            if (r) WinHttpCloseHandle(r);
            if (c) WinHttpCloseHandle(c);
            WinHttpCloseHandle(s);

            // Якщо це не остання спроба — чекаємо пів секунди і пробуємо знову
            if (attempt < 5) {
                Log("Retry connection " + std::to_string(attempt) + "...");
                Sleep(500);
            } else {
                Log("Failed to connect after 5 attempts.");
            }
        }
        return status == 200;
    }
}

namespace Tts
{
    void Stop()
    {
        ++g_gen;
        PlaySoundW(nullptr, nullptr, 0);
    }

    void Speak(const std::string& text, const std::string& voice)
    {
        const std::string clean = TruncateUtf8(CleanForSpeech(text), 800);
        if (clean.empty()) return;

        Stop();
        const unsigned my = g_gen.load();

        std::thread([=]() {
            const std::string body =
                "{\"model\":\"tts-1\",\"input\":\"" + EscapeJson(clean) +
                "\",\"voice\":\"" + EscapeJson(voice) +
                "\",\"response_format\":\"wav\"}";

            std::string wav;
            DWORD st = 0;
            Log("request, voice=" + voice + ", bytes=" + std::to_string(clean.size()));

            if (!PostJson(L"/v1/audio/speech", body, wav, st) || st != 200 || wav.size() < 44)
            {
                Log("failed, status=" + std::to_string(st) + ", size=" + std::to_string(wav.size()) +
                    (wav.size() < 300 ? ", body=" + wav : std::string()));
                return;
            }
            if (my != g_gen) { Log("cancelled"); return; }

            std::lock_guard<std::mutex> lk(g_playMutex);
            if (my != g_gen) return;

            Log("playing, wav bytes=" + std::to_string(wav.size()));
            const BOOL ok = PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr,
                                       SND_MEMORY | SND_SYNC | SND_NODEFAULT);
            Log(ok ? "done" : "PlaySound failed");
        }).detach();
    }
}