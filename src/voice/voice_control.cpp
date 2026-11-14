#include "voice/voice_control.h"
#include "voice/voice_input.h"
#include "chat/chat_controller.h"
#include "settings/app_state.h"
#include "settings/prefs.h"
#include "util/text_utils.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <mutex>

namespace
{
    // ============================================================
    // WAKE-СЛОВО
    // ============================================================
    // Шукає wake-слово без урахування регістру; command = текст після нього.
    bool ExtractWakeCommand(const std::string& text, std::string& command)
    {
        const std::wstring w = TextUtil::Utf8ToWide(text);
        if (w.empty()) return false;

        std::wstring lower = w;
        CharLowerBuffW(&lower[0], (DWORD)lower.size());

        static const wchar_t* kWake[] = { L"luma", L"лума", L"люма", L"льюма" };
        size_t bestPos = std::wstring::npos, bestLen = 0;
        for (const wchar_t* wake : kWake)
        {
            const size_t len = wcslen(wake);
            const size_t pos = lower.find(wake);
            if (pos != std::wstring::npos && pos < bestPos) { bestPos = pos; bestLen = len; }
        }
        if (bestPos == std::wstring::npos) return false;

        const std::wstring rest = w.substr(bestPos + bestLen);
        size_t start = 0;
        while (start < rest.size() && (rest[start] == L' ' || rest[start] == L',' || rest[start] == L'.' ||
                                       rest[start] == L'!' || rest[start] == L':' || rest[start] == L'-' ||
                                       rest[start] == L'\t'))
            ++start;

        command = TextUtil::Trim(TextUtil::WideToUtf8(rest.substr(start)));
        return true;
    }

    // Команди приходять з потоку Whisper; UI забирає їх у своєму потоці.
    std::mutex               g_voiceMutex;
    std::vector<std::string> g_voiceCommands;

    void PushCommand(const std::string& cmd)
    {
        std::lock_guard<std::mutex> lock(g_voiceMutex);
        if (g_voiceCommands.size() < 4) g_voiceCommands.push_back(cmd);
    }

    // ============================================================
    // МІКРОФОН
    // ============================================================
    // Чутливість 0..100% -> поріг RMS (логарифмічно): 0% = 3000 (майже не чує), 100% = 150 (чує все).
    int SensitivityToThreshold(int sens)
    {
        sens = std::clamp(sens, 0, 100);
        return (int)(3000.0 * std::pow(150.0 / 3000.0, sens / 100.0));
    }

    // ============================================================
    // WHISPER
    // ============================================================
    std::vector<VoiceCtl::WhisperModelInfo> g_whisperModels;
    std::string g_whisperActive;
    std::string g_whisperActivePath;

    // Яку модель реально брати: обрану вручну, інакше — найкращу з наявних.
    std::string ResolveWhisperPath(std::string& nameOut)
    {
        const std::string& choice = Prefs::Get().whisperChoice;

        if (choice != "auto")
            for (const auto& m : g_whisperModels)
                if (m.name == choice) { nameOut = m.name; return m.path; }

        static const char* kPreferred[] = {
            "ggml-large-v3-turbo-q5_0.bin", "ggml-large-v3-turbo.bin",
            "ggml-medium.bin", "ggml-medium-q5_0.bin", "ggml-small.bin", "ggml-small-q5_1.bin", "ggml-base.bin",
        };
        for (const char* pref : kPreferred)
            for (const auto& m : g_whisperModels)
                if (m.name == pref) { nameOut = m.name; return m.path; }

        if (!g_whisperModels.empty()) { nameOut = g_whisperModels.front().name; return g_whisperModels.front().path; }
        return {};
    }
}

namespace VoiceCtl
{
void Init()
{
    static bool done = false;
    if (done) return;
    done = true;

    Prefs::LoadAll();

    // У чат потрапляють лише помилки; службові повідомлення не показуємо.
    VoiceInput::Get().SetDebugCallback([](const std::string& msg) {
        if (msg.rfind("Voice Error", 0) == 0) Chat::AddHistory("notice", msg);
    });

    // Колбек іде з worker-потоку Whisper: тут лише чат (під м'ютексом) і черга команд.
    VoiceInput::Get().SetOnTranscript([](const std::string& text, const std::string& error) {
        if (!error.empty()) { Chat::AddHistory("notice", "Voice Error: " + error); return; }
        if (text.empty())   return;   // шум/тиша — ігноруємо

        std::string command;
        if (ExtractWakeCommand(text, command) && !command.empty())
        {
            Chat::AddHistory("notice", "Розпізнано: " + text);
            PushCommand(command);
        }
        // Без слова "Лума" — нічого не робимо.
    });

    ApplyMicSettings();
    ScanWhisperModels();
    ApplyWhisperChoice(true);
}

void Update()
{
    // Якщо мікрофон не відкрився — вимикаємо режим прослуховування.
    if (VoiceInput::Get().ConsumeStartFailure()) g_isListening = false;

    if (g_isListening && !VoiceInput::Get().IsListening())
        VoiceInput::Get().StartListening();
    else if (!g_isListening && VoiceInput::Get().IsListening())
        VoiceInput::Get().StopListening();
}

bool PopCommand(std::string& cmd)
{
    std::lock_guard<std::mutex> lock(g_voiceMutex);
    if (g_voiceCommands.empty()) return false;
    cmd = g_voiceCommands.front();
    g_voiceCommands.erase(g_voiceCommands.begin());
    return true;
}

void ApplyMicSettings()
{
    const Prefs::Data& p = Prefs::Get();
    VoiceInput::Get().SetSpeechThreshold(SensitivityToThreshold(p.micSensitivity));
    VoiceInput::Get().SetInputDevice(p.micDevice);
}

float LevelPos(double rms)
{
    const double v = std::log(1.0 + std::max(0.0, rms)) / std::log(1.0 + 8000.0);
    return (float)std::clamp(v, 0.0, 1.0);
}

void ScanWhisperModels()
{
    g_whisperModels.clear();
    const std::string modelsDir = TextUtil::FindUpwardsDir("models");
    if (modelsDir.empty()) return;

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((modelsDir + "\\ggml-*.bin").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        WhisperModelInfo m;
        m.name = fd.cFileName;
        m.path = modelsDir + "\\" + fd.cFileName;
        m.sizeMb = (double)(((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow) / (1024.0 * 1024.0);
        g_whisperModels.push_back(std::move(m));
    } while (FindNextFileA(h, &fd));
    FindClose(h);

    std::sort(g_whisperModels.begin(), g_whisperModels.end(),
              [](const WhisperModelInfo& a, const WhisperModelInfo& b) { return a.sizeMb < b.sizeMb; });
}

const std::vector<WhisperModelInfo>& WhisperModels() { return g_whisperModels; }
const std::string& ActiveWhisper() { return g_whisperActive; }

void ApplyWhisperChoice(bool announce)
{
    std::string name;
    const std::string path = ResolveWhisperPath(name);
    g_whisperActive = name;

    if (path.empty())
    {
        if (announce) Chat::AddHistory("notice", "Voice Error: у models/ немає жодної моделі Whisper (ggml-*.bin).");
        return;
    }
    if (path == g_whisperActivePath) return;

    g_whisperActivePath = path;
    VoiceInput::Get().SetModelPath(path);   // перезавантажиться у фоні
}

} // namespace VoiceCtl
