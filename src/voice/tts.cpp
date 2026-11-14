#include "voice/tts.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sapi.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "sapi.lib")

namespace {

std::thread             g_thread;
std::mutex              g_mutex;
std::condition_variable g_cv;
std::string             g_pending;
std::string             g_voiceName;
bool                    g_hasPending = false;
bool                    g_stopReq    = false;
bool                    g_quit       = false;

std::atomic<bool> g_ready{ false };
std::atomic<bool> g_speaking{ false };
std::atomic<int>  g_rate{ 0 };

std::wstring Widen(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string Narrow(const wchar_t* w)
{
    if (!w || !*w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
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

        if (in.compare(i, 4, "http") == 0)
        {
            while (i < in.size() && !std::isspace(static_cast<unsigned char>(in[i]))) ++i;
            continue;
        }
        if (c >= 0xF0) { i += 4; continue; }   // емодзі (4 байти)
        if (c == 0xE2 && i + 2 < in.size() &&
            static_cast<unsigned char>(in[i + 1]) >= 0x98 &&
            static_cast<unsigned char>(in[i + 1]) <= 0x9E) { i += 3; continue; }
        if (c == 0xEF && i + 2 < in.size() &&
            static_cast<unsigned char>(in[i + 1]) == 0xB8) { i += 3; continue; }

        if (c == '*' || c == '#' || c == '`' || c == '>' || c == '|') { ++i; continue; }
        if (c == '\n' || c == '\r' || c == '\t') { out += ' '; ++i; continue; }

        out += static_cast<char>(c);
        ++i;
    }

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

// Якщо в системі встановлений український голос (LCID 0x0422) — беремо його.
// Інакше лишається голос Windows за замовчуванням.
void PickUkrainianVoice(ISpVoice* voice)
{
    ISpObjectTokenCategory* cat = nullptr;
    if (FAILED(CoCreateInstance(CLSID_SpObjectTokenCategory, nullptr, CLSCTX_ALL,
                                IID_ISpObjectTokenCategory, reinterpret_cast<void**>(&cat))) || !cat)
        return;

    IEnumSpObjectTokens* en = nullptr;
    if (SUCCEEDED(cat->SetId(SPCAT_VOICES, FALSE)) &&
        SUCCEEDED(cat->EnumTokens(L"Language=422", nullptr, &en)) && en)
    {
        ISpObjectToken* tok = nullptr;
        ULONG got = 0;
        if (SUCCEEDED(en->Next(1, &tok, &got)) && got == 1 && tok)
        {
            if (SUCCEEDED(voice->SetVoice(tok)))
            {
                LPWSTR name = nullptr;
                if (SUCCEEDED(tok->GetStringValue(nullptr, &name)) && name)
                {
                    std::lock_guard<std::mutex> lk(g_mutex);
                    g_voiceName = Narrow(name);
                    CoTaskMemFree(name);
                }
            }
            tok->Release();
        }
        en->Release();
    }
    cat->Release();
}

void WorkerMain()
{
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;

    ISpVoice* voice = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_ALL, IID_ISpVoice,
                                   reinterpret_cast<void**>(&voice))) && voice)
    {
        PickUkrainianVoice(voice);
        g_ready = true;

        std::unique_lock<std::mutex> lk(g_mutex);
        while (!g_quit)
        {
            g_cv.wait_for(lk, std::chrono::milliseconds(50),
                          [] { return g_hasPending || g_stopReq || g_quit; });
            if (g_quit) break;

            if (g_hasPending || g_stopReq)
            {
                const bool hasText = g_hasPending;
                std::string text;
                if (hasText) text = std::move(g_pending);
                g_pending.clear();
                g_hasPending = false;
                g_stopReq    = false;
                lk.unlock();

                if (hasText)
                {
                    voice->SetRate(g_rate.load());
                    const std::wstring w = Widen(text);
                    voice->Speak(w.c_str(), SPF_ASYNC | SPF_PURGEBEFORESPEAK | SPF_IS_NOT_XML, nullptr);
                    g_speaking = true;
                }
                else
                {
                    voice->Speak(L"", SPF_ASYNC | SPF_PURGEBEFORESPEAK, nullptr);
                    g_speaking = false;
                }
                lk.lock();
            }

            if (g_speaking)
            {
                SPVOICESTATUS st = {};
                if (SUCCEEDED(voice->GetStatus(&st, nullptr)) && (st.dwRunningState & SPRS_DONE))
                    g_speaking = false;
            }
        }
        lk.unlock();

        voice->Speak(L"", SPF_PURGEBEFORESPEAK, nullptr);
        voice->Release();
    }

    g_speaking = false;
    g_ready    = false;
    CoUninitialize();
}

} // namespace

namespace Tts {

void Init()
{
    if (g_thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_quit = false;
    }
    g_thread = std::thread(WorkerMain);
}

void Shutdown()
{
    if (!g_thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_quit = true;
    }
    g_cv.notify_all();
    g_thread.join();
}

void Speak(const std::string& utf8Text)
{
    const std::string clean = TruncateUtf8(CleanForSpeech(utf8Text), 1200);
    if (clean.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_pending    = clean;
        g_hasPending = true;
        g_stopReq    = false;
    }
    g_cv.notify_all();
}

void Stop()
{
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_pending.clear();
        g_hasPending = false;
        g_stopReq    = true;
    }
    g_cv.notify_all();
}

bool IsReady()    { return g_ready.load(); }
bool IsSpeaking() { return g_speaking.load(); }

std::string VoiceName()
{
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_voiceName;
}

void SetRate(int rate)
{
    if (rate < -10) rate = -10;
    if (rate > 10)  rate = 10;
    g_rate = rate;
}

} // namespace Tts