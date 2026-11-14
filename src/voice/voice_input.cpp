#include "voice/voice_input.h"
#include "whisper.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#pragma comment(lib, "winmm.lib")

// ============================================================
// НАЛАШТУВАННЯ
// ============================================================
namespace
{
    constexpr int    kSampleRate     = 16000;
    constexpr int    kChunkMs        = 100;                              // розмір одного буфера waveIn
    constexpr int    kChunkSamples   = kSampleRate * kChunkMs / 1000;    // 1600
    constexpr int    kNumBuffers     = 8;                                // кільце буферів (0.8 с запасу)
    constexpr int    kPreRollChunks  = 3;                                // 0.3 с ПЕРЕД початком мови
    constexpr int    kEndSilenceMs   = 900;                              // тиша, що завершує фразу
    constexpr int    kMaxUtteranceMs = 15000;                            // жорстка межа довжини фрази
    constexpr int    kMinVoicedMs    = 200;                              // коротші «клацання» ігноруємо
    constexpr size_t kMinWhisperSamples = kSampleRate * 12 / 10;         // Whisper хоче >= 1 с -> добиваємо тишею до 1.2 с
    constexpr size_t kMaxPending     = 2;                                // скільки фраз може чекати розпізнавання
}

// ============================================================
// СТАН
// ============================================================
namespace
{
    std::atomic<bool>     g_listening{ false };
    std::atomic<int>      g_processing{ 0 };
    std::atomic<int>      g_micVolume{ 0 };
    std::atomic<bool>     g_startFailed{ false };
    std::atomic<unsigned> g_fileCounter{ 0 };
    std::atomic<int>      g_speechRms{ 800 };   // поріг мови (фон ~377, голос ~17000); змінюється з UI

    // Колбеки + шлях до моделі
    std::mutex  g_cbMutex;
    std::function<void(const std::string&, const std::string&)> g_onTranscript;
    std::function<void(const std::string&)>                      g_debugCb;
    std::string g_modelPath;
    std::string g_inputDevice;                  // назва мікрофона ("" = системний), під g_cbMutex

    // Керування capture-потоком
    std::mutex  g_ctrlMutex;
    std::thread g_captureThread;

    // Черга розпізнавання
    std::mutex                 g_jobMutex;
    std::condition_variable    g_jobCv;
    std::deque<std::wstring>   g_jobs;          // порожній рядок = «прогріти модель»
    std::thread                g_worker;
    bool                       g_workerQuit = false;

    // Whisper-контекст (не thread-safe -> під м'ютексом)
    std::mutex       g_whisperMutex;
    whisper_context* g_wctx = nullptr;
    std::string      g_wctxPath;

    void Log(const std::string& msg)
    {
        std::function<void(const std::string&)> cb;
        { std::lock_guard<std::mutex> lk(g_cbMutex); cb = g_debugCb; }
        if (cb) cb(msg);
    }

    std::string GetModelPath()
    {
        std::lock_guard<std::mutex> lk(g_cbMutex);
        return g_modelPath;
    }

    // ---------- UTF-8 -> UTF-16 ----------
    std::wstring Utf8ToWide(const std::string& s)
    {
        if (s.empty()) return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
        if (n <= 0) return {};
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
        return w;
    }

    std::string WideToUtf8(const wchar_t* w)
    {
        if (!w || !*w) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
        if (n <= 1) return {};
        std::string s((size_t)n - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
        return s;
    }

    // ---------- Пристрої запису ----------
    std::string GetInputDeviceName()
    {
        std::lock_guard<std::mutex> lk(g_cbMutex);
        return g_inputDevice;
    }

    // Індекс пристрою за назвою; -1, якщо такого немає.
    int FindInputDeviceId(const std::string& name)
    {
        const UINT n = waveInGetNumDevs();
        for (UINT i = 0; i < n; ++i)
        {
            WAVEINCAPSW caps = {};
            if (waveInGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR &&
                WideToUtf8(caps.szPname) == name)
                return (int)i;
        }
        return -1;
    }

    // ---------- WAV ----------
#pragma pack(push, 1)
    struct WavHeader
    {
        char     riff[4];
        uint32_t chunkSize;
        char     wave[4];
        char     fmt[4];
        uint32_t fmtSize;
        uint16_t audioFormat;
        uint16_t numChannels;
        uint32_t sampleRate;
        uint32_t byteRate;
        uint16_t blockAlign;
        uint16_t bitsPerSample;
        char     data[4];
        uint32_t dataSize;
    };
#pragma pack(pop)
    static_assert(sizeof(WavHeader) == 44, "WAV header must be 44 bytes");

    // Файловий ввід-вивід через Win32 (працює з будь-якими шляхами, без std::filesystem/ofstream(wstring)).
    bool WriteFileBytes(const std::wstring& path, const void* a, size_t aSize, const void* b, size_t bSize)
    {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        DWORD w1 = 0, w2 = 0;
        const BOOL ok1 = WriteFile(h, a, (DWORD)aSize, &w1, nullptr);
        const BOOL ok2 = WriteFile(h, b, (DWORD)bSize, &w2, nullptr);
        CloseHandle(h);
        return ok1 && ok2 && w1 == aSize && w2 == bSize;
    }

    bool ReadFileBytes(const std::wstring& path, std::vector<char>& out)
    {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        LARGE_INTEGER size = {};
        if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 || size.QuadPart > (64LL << 20))
        {
            CloseHandle(h);
            return false;
        }

        out.resize((size_t)size.QuadPart);
        size_t done = 0;
        while (done < out.size())
        {
            DWORD got = 0;
            if (!ReadFile(h, out.data() + done, (DWORD)(out.size() - done), &got, nullptr) || got == 0) break;
            done += got;
        }
        CloseHandle(h);
        out.resize(done);
        return done > 0;
    }

    bool WriteWav(const std::wstring& path, const std::vector<short>& pcm)
    {
        const uint32_t dataBytes = (uint32_t)(pcm.size() * sizeof(short));
        WavHeader h;
        std::memcpy(h.riff, "RIFF", 4);
        h.chunkSize     = 36 + dataBytes;
        std::memcpy(h.wave, "WAVE", 4);
        std::memcpy(h.fmt, "fmt ", 4);
        h.fmtSize       = 16;
        h.audioFormat   = 1;                    // PCM
        h.numChannels   = 1;
        h.sampleRate    = kSampleRate;
        h.byteRate      = kSampleRate * 2;
        h.blockAlign    = 2;
        h.bitsPerSample = 16;
        std::memcpy(h.data, "data", 4);
        h.dataSize      = dataBytes;

        return WriteFileBytes(path, &h, sizeof(h), pcm.data(), dataBytes);
    }

    // Читає WAV, шукаючи чанки "fmt " і "data" (не покладаємось на «рівно 44 байти»).
    bool ReadWav(const std::wstring& path, std::vector<float>& out, std::string& err)
    {
        std::vector<char> buf;
        if (!ReadFileBytes(path, buf)) { err = "Cannot read WAV file."; return false; }
        if (buf.size() < 44) { err = "WAV file is empty."; return false; }

        if (std::memcmp(buf.data(), "RIFF", 4) != 0 || std::memcmp(buf.data() + 8, "WAVE", 4) != 0)
        {
            err = "Not a WAV file.";
            return false;
        }

        bool   haveFmt = false;
        size_t dataPos = 0, dataLen = 0;
        size_t pos = 12;
        while (pos + 8 <= buf.size())
        {
            uint32_t len;
            std::memcpy(&len, buf.data() + pos + 4, 4);
            const char* id = buf.data() + pos;

            if (std::memcmp(id, "fmt ", 4) == 0 && pos + 8 + 16 <= buf.size())
            {
                uint16_t format, channels, bits;
                uint32_t rate;
                std::memcpy(&format,   buf.data() + pos + 8,  2);
                std::memcpy(&channels, buf.data() + pos + 10, 2);
                std::memcpy(&rate,     buf.data() + pos + 12, 4);
                std::memcpy(&bits,     buf.data() + pos + 22, 2);
                if (format != 1 || channels != 1 || rate != kSampleRate || bits != 16)
                {
                    err = "Unsupported WAV format (need 16 kHz mono PCM16).";
                    return false;
                }
                haveFmt = true;
            }
            else if (std::memcmp(id, "data", 4) == 0)
            {
                dataPos = pos + 8;
                dataLen = std::min<size_t>(len, buf.size() - dataPos);
                break;
            }
            pos += 8 + (size_t)len + (len & 1);
        }

        if (!haveFmt || dataLen < 2) { err = "WAV has no audio data."; return false; }

        const size_t n = dataLen / 2;
        out.resize(n);
        const short* s = reinterpret_cast<const short*>(buf.data() + dataPos);
        for (size_t i = 0; i < n; ++i) out[i] = (float)s[i] / 32768.0f;
        return true;
    }

    std::wstring NewTempWavPath()
    {
        wchar_t tmp[MAX_PATH] = {};
        const DWORD n = GetTempPathW(MAX_PATH, tmp);
        std::wstring dir = (n > 0 && n < MAX_PATH) ? std::wstring(tmp) : std::wstring(L".\\");
        // Унікальне ім'я: наступна фраза не перезапише файл, який ще розпізнається.
        return dir + L"luma_voice_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
               std::to_wstring(++g_fileCounter) + L".wav";
    }

    // ---------- Whisper ----------
    // Викликати лише під g_whisperMutex.
    bool EnsureContext(const std::string& model, std::string& err)
    {
        if (g_wctx && g_wctxPath == model) return true;

        if (g_wctx) { whisper_free(g_wctx); g_wctx = nullptr; }

        whisper_context_params cp = whisper_context_default_params();
        cp.use_gpu = false;

        g_wctx = whisper_init_from_file_with_params(model.c_str(), cp);
        if (!g_wctx)
        {
            err = "Не вдалося завантажити модель Whisper: " + model;
            return false;
        }
        g_wctxPath = model;
        return true;
    }

    std::string CleanText(std::string t)
    {
        const size_t a = t.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return {};
        const size_t b = t.find_last_not_of(" \t\r\n");
        t = t.substr(a, b - a + 1);

        // Whisper на тиші/шумі видає «[BLANK_AUDIO]», «(музика)» тощо — це не мова.
        if ((t.front() == '[' && t.back() == ']') || (t.front() == '(' && t.back() == ')'))
            return {};
        return t;
    }

    bool Transcribe(const std::wstring& wavPath, const std::string& model, std::string& text, std::string& err)
    {
        std::vector<float> pcm;
        if (!ReadWav(wavPath, pcm, err)) return false;

        std::lock_guard<std::mutex> lk(g_whisperMutex);
        if (!EnsureContext(model, err)) return false;

        const unsigned hw = std::thread::hardware_concurrency();
        const int threads = (int)std::max(1u, std::min(8u, hw / 2));

        // Нормалізація гучності: тихий мікрофон — головна причина «каші» у розпізнаванні.
        float peak = 0.0f;
        for (float v : pcm) peak = std::max(peak, std::fabs(v));
        if (peak > 0.01f)
        {
            const float gain = std::min(0.9f / peak, 8.0f);
            if (gain > 1.05f) for (float& v : pcm) v *= gain;
        }

        // Beam search точніший за greedy (на коротких фразах різниця в часі непомітна).
        whisper_full_params p = whisper_full_default_params(WHISPER_SAMPLING_BEAM_SEARCH);
        p.beam_search.beam_size = 5;
        p.print_progress   = false;
        p.print_special    = false;
        p.print_realtime   = false;
        p.print_timestamps = false;
        p.translate        = false;
        p.language         = "uk";
        p.single_segment   = true;
        p.no_context       = true;
        p.n_threads        = threads;

        // Підказка зі словником: Whisper краще пише «ютуб», «дискорд», «Люма» замість «Туба», «Криїю».
        // Це лише слова, не команди — щоб на тиші він не «вигадував» наказів.
        static const char* kPrompt = "Лума. Ютуб, Дискорд, Стім, Хром, Телеграм, Спотіфай, Google, Notepad.";
        p.initial_prompt = kPrompt;

        if (whisper_full(g_wctx, p, pcm.data(), (int)pcm.size()) != 0)
        {
            err = "Помилка інференсу Whisper.";
            return false;
        }

        std::string result;
        const int nSeg = whisper_full_n_segments(g_wctx);
        for (int i = 0; i < nSeg; ++i) result += whisper_full_get_segment_text(g_wctx, i);

        text = CleanText(result);
        return true;
    }

    // ---------- Черга розпізнавання ----------
    void WorkerLoop()
    {
        for (;;)
        {
            std::wstring job;
            {
                std::unique_lock<std::mutex> lk(g_jobMutex);
                g_jobCv.wait(lk, [] { return g_workerQuit || !g_jobs.empty(); });
                if (g_workerQuit) return;
                job = std::move(g_jobs.front());
                g_jobs.pop_front();
            }

            const std::string model = GetModelPath();

            if (job.empty())   // прогрів моделі
            {
                std::string err;
                if (!model.empty())
                {
                    std::lock_guard<std::mutex> lk(g_whisperMutex);
                    if (!EnsureContext(model, err)) Log("Voice Error: " + err);
                }
                continue;
            }

            std::string text, err;
            if (model.empty()) err = "Шлях до моделі Whisper не задано.";
            else               Transcribe(job, model, text, err);

            DeleteFileW(job.c_str());
            --g_processing;

            std::function<void(const std::string&, const std::string&)> cb;
            { std::lock_guard<std::mutex> lk(g_cbMutex); cb = g_onTranscript; }
            if (cb) cb(text, err);
        }
    }

    // Запускає worker (якщо ще не запущений) і додає завдання.
    void Enqueue(std::wstring job)
    {
        {
            std::lock_guard<std::mutex> lk(g_jobMutex);
            if (!g_worker.joinable()) { g_workerQuit = false; g_worker = std::thread(WorkerLoop); }

            if (!job.empty())
            {
                // Не накопичуємо гору старих фраз: відкидаємо найстаріші.
                while (g_jobs.size() >= kMaxPending)
                {
                    if (!g_jobs.front().empty())
                    {
                        DeleteFileW(g_jobs.front().c_str());
                        --g_processing;
                    }
                    g_jobs.pop_front();
                }
                ++g_processing;
            }
            g_jobs.push_back(std::move(job));
        }
        g_jobCv.notify_one();
    }

    // ---------- Сегментація мови ----------
    struct Segmenter
    {
        std::deque<std::vector<short>> preRoll;
        std::vector<short>             pcm;
        bool active    = false;
        int  voicedMs  = 0;
        int  silenceMs = 0;
    };

    void FinishUtterance(Segmenter& s)
    {
        if (s.voicedMs >= kMinVoicedMs)
        {
            if (s.pcm.size() < kMinWhisperSamples) s.pcm.resize(kMinWhisperSamples, 0);

            const std::wstring path = NewTempWavPath();
            if (WriteWav(path, s.pcm)) Enqueue(path);
            else Log("Voice Error: Не вдалося записати тимчасовий WAV.");
        }
        s.pcm.clear();
        s.preRoll.clear();
        s.active    = false;
        s.voicedMs  = 0;
        s.silenceMs = 0;
    }

    void FeedChunk(Segmenter& s, const short* x, size_t n)
    {
        if (n == 0) return;

        double sum = 0.0;
        for (size_t i = 0; i < n; ++i) sum += (double)x[i] * (double)x[i];
        const double rms = std::sqrt(sum / (double)n);
        g_micVolume = (int)rms;
        const bool loud = rms > (double)g_speechRms.load();

        if (!s.active)
        {
            s.preRoll.emplace_back(x, x + n);
            while (s.preRoll.size() > (size_t)kPreRollChunks) s.preRoll.pop_front();
            if (!loud) return;

            // Початок фрази: беремо і pre-roll, щоб не відрізати перший склад.
            s.active = true;
            s.pcm.clear();
            for (const auto& c : s.preRoll) s.pcm.insert(s.pcm.end(), c.begin(), c.end());
            s.preRoll.clear();
            s.voicedMs  = kChunkMs;
            s.silenceMs = 0;
            return;
        }

        s.pcm.insert(s.pcm.end(), x, x + n);
        if (loud) { s.voicedMs += kChunkMs; s.silenceMs = 0; }
        else      { s.silenceMs += kChunkMs; }

        const int totalMs = (int)(s.pcm.size() * 1000 / kSampleRate);
        if (s.silenceMs >= kEndSilenceMs || totalMs >= kMaxUtteranceMs)
            FinishUtterance(s);
    }

    // ---------- Запис ----------
    bool IsDone(const WAVEHDR& h)
    {
        // dwFlags змінює драйвер з іншого потоку -> читаємо як volatile.
        return (*reinterpret_cast<const volatile DWORD*>(&h.dwFlags) & WHDR_DONE) != 0;
    }

    void CaptureLoop()
    {
        auto fail = [](const std::string& msg)
        {
            Log("Voice Error: " + msg);
            g_startFailed = true;     // ВАЖЛИВО: спочатку прапорець, потім g_listening
            g_listening   = false;
        };

        HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!evt) { fail("CreateEvent failed."); return; }

        WAVEFORMATEX wfx = {};
        wfx.wFormatTag      = WAVE_FORMAT_PCM;
        wfx.nChannels       = 1;
        wfx.nSamplesPerSec  = kSampleRate;
        wfx.wBitsPerSample  = 16;
        wfx.nBlockAlign     = wfx.nChannels * wfx.wBitsPerSample / 8;
        wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

        // Вибраний користувачем мікрофон; якщо його вже немає — системний за замовчуванням.
        UINT deviceId = WAVE_MAPPER;
        const std::string wantedDevice = GetInputDeviceName();
        if (!wantedDevice.empty())
        {
            const int id = FindInputDeviceId(wantedDevice);
            if (id >= 0) deviceId = (UINT)id;
            else Log("Mic '" + wantedDevice + "' not found, using system default.");
        }

        HWAVEIN hIn = nullptr;
        MMRESULT r = waveInOpen(&hIn, deviceId, &wfx, (DWORD_PTR)evt, 0, CALLBACK_EVENT);
        if (r != MMSYSERR_NOERROR)
        {
            char text[256] = {};
            waveInGetErrorTextA(r, text, sizeof(text));
            CloseHandle(evt);
            fail(std::string("Не вдалося відкрити мікрофон: ") + text);
            return;
        }

        std::vector<std::vector<short>> data((size_t)kNumBuffers, std::vector<short>((size_t)kChunkSamples));
        WAVEHDR hdr[kNumBuffers] = {};
        bool ok = true;

        for (int i = 0; i < kNumBuffers && ok; ++i)
        {
            hdr[i].lpData         = reinterpret_cast<LPSTR>(data[(size_t)i].data());
            hdr[i].dwBufferLength = (DWORD)(kChunkSamples * sizeof(short));
            ok = waveInPrepareHeader(hIn, &hdr[i], sizeof(WAVEHDR)) == MMSYSERR_NOERROR &&
                 waveInAddBuffer(hIn, &hdr[i], sizeof(WAVEHDR))     == MMSYSERR_NOERROR;
        }
        if (ok) ok = waveInStart(hIn) == MMSYSERR_NOERROR;

        if (!ok) fail("Не вдалося запустити запис з мікрофона.");
        else
        {
            Segmenter seg;
            int next = 0;

            while (g_listening)
            {
                WaitForSingleObject(evt, 100);   // прокидаємось по події або кожні 100 мс

                // Забираємо ВСІ готові буфери по порядку й одразу повертаємо їх драйверу.
                // dwFlags вручну НЕ чіпаємо: інакше зникне WHDR_PREPARED і waveInAddBuffer
                // поверне WAVERR_UNPREPARED (буфер більше ніколи не повернеться).
                while (g_listening && IsDone(hdr[next]))
                {
                    const size_t n = hdr[next].dwBytesRecorded / sizeof(short);
                    FeedChunk(seg, data[(size_t)next].data(), n);

                    if (waveInAddBuffer(hIn, &hdr[next], sizeof(WAVEHDR)) != MMSYSERR_NOERROR)
                    {
                        fail("waveInAddBuffer failed.");
                        break;
                    }
                    next = (next + 1) % kNumBuffers;
                }
            }
        }

        // Коректне звільнення: stop -> reset (повертає всі буфери) -> unprepare -> close.
        waveInStop(hIn);
        waveInReset(hIn);
        for (int i = 0; i < kNumBuffers; ++i)
            if (hdr[i].dwFlags & WHDR_PREPARED)
                waveInUnprepareHeader(hIn, &hdr[i], sizeof(WAVEHDR));
        waveInClose(hIn);
        CloseHandle(evt);
        g_micVolume = 0;
    }
}

// ============================================================
// VoiceInput
// ============================================================
VoiceInput& VoiceInput::Get()
{
    static VoiceInput instance;
    return instance;
}

VoiceInput::~VoiceInput()
{
    Shutdown();
}

bool VoiceInput::IsListening() const  { return g_listening; }
bool VoiceInput::IsProcessing() const { return g_processing > 0; }
int  VoiceInput::GetMicVolume() const { return g_micVolume; }

void VoiceInput::SetSpeechThreshold(int rms)
{
    g_speechRms = std::max(50, std::min(20000, rms));
}

int VoiceInput::GetSpeechThreshold() const
{
    return g_speechRms;
}

std::string VoiceInput::GetInputDevice() const
{
    return GetInputDeviceName();
}

void VoiceInput::SetInputDevice(const std::string& name)
{
    {
        std::lock_guard<std::mutex> lk(g_cbMutex);
        if (g_inputDevice == name) return;
        g_inputDevice = name;
    }
    if (g_listening)   // перезапускаємо запис на новому пристрої
    {
        StopListening();
        StartListening();
    }
}

std::vector<std::string> VoiceInput::ListInputDevices()
{
    std::vector<std::string> out;
    const UINT n = waveInGetNumDevs();
    for (UINT i = 0; i < n; ++i)
    {
        WAVEINCAPSW caps = {};
        if (waveInGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
        {
            const std::string name = WideToUtf8(caps.szPname);
            if (!name.empty()) out.push_back(name);
        }
    }
    return out;
}

bool VoiceInput::ConsumeStartFailure()
{
    return g_startFailed.exchange(false);
}

void VoiceInput::SetDebugCallback(std::function<void(const std::string&)> callback)
{
    std::lock_guard<std::mutex> lk(g_cbMutex);
    g_debugCb = std::move(callback);
}

void VoiceInput::SetOnTranscript(std::function<void(const std::string&, const std::string&)> callback)
{
    std::lock_guard<std::mutex> lk(g_cbMutex);
    g_onTranscript = std::move(callback);
}

void VoiceInput::SetModelPath(const std::string& path)
{
    {
        std::lock_guard<std::mutex> lk(g_cbMutex);
        g_modelPath = path;
    }
    if (!path.empty()) Enqueue(std::wstring());   // прогрів моделі у фоні
}

void VoiceInput::StartListening()
{
    std::lock_guard<std::mutex> lk(g_ctrlMutex);
    if (g_listening && g_captureThread.joinable()) return;

    if (g_captureThread.joinable()) g_captureThread.join();   // попередній запуск уже завершився

    g_startFailed = false;
    g_listening   = true;
    g_captureThread = std::thread(CaptureLoop);
}

void VoiceInput::StopListening()
{
    std::lock_guard<std::mutex> lk(g_ctrlMutex);
    g_listening = false;
    if (g_captureThread.joinable()) g_captureThread.join();
}

void VoiceInput::Shutdown()
{
    StopListening();

    {
        std::lock_guard<std::mutex> lk(g_jobMutex);
        g_workerQuit = true;
    }
    g_jobCv.notify_all();
    if (g_worker.joinable()) g_worker.join();

    {
        std::lock_guard<std::mutex> lk(g_jobMutex);
        for (const std::wstring& j : g_jobs)
            if (!j.empty()) { DeleteFileW(j.c_str()); --g_processing; }
        g_jobs.clear();
        g_workerQuit = false;
    }

    std::lock_guard<std::mutex> lk(g_whisperMutex);
    if (g_wctx) { whisper_free(g_wctx); g_wctx = nullptr; g_wctxPath.clear(); }
}

// Синхронна версія (для сумісності): розпізнає один WAV у поточному потоці.
std::string TranscribeAudioLocal(const std::string& wavPath, const std::string& modelPath)
{
    ++g_processing;
    std::string text, err;
    const bool ok = Transcribe(Utf8ToWide(wavPath), modelPath, text, err);
    --g_processing;
    return ok ? text : ("ERROR: " + err);
}