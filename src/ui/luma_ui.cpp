#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "luma_ui.h"
#include "imgui.h"
#include "../ai/local_model.h"
#include "../ai/gemini_provider.h"
#include "../ai/groq_provider.h"
#include "../ai/tools.h"
#include "../core/app_state.h"
#include "../voice/voice_input.h"
#include "../voice/tts.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <cstring>

// ============================================================
// АВТОЗАПУСК HOLOSTTS
// ============================================================
static void AddHistory(const char* role, const std::string& text);
static PROCESS_INFORMATION g_ttsProcess = { 0 };
static bool g_ttsProcessRunning = false;

static std::string FindTtsServerPath()
{
    char cwd[MAX_PATH] = {};
    const DWORD n = GetCurrentDirectoryA(MAX_PATH, cwd);
    if (n == 0 || n >= MAX_PATH) return {};

    std::string dir = cwd;
    for (int i = 0; i < 6; ++i) // Шукаємо вгору до 6 рівнів
    {
        const std::string candidate = dir + "\\tts_engine\\holos-server.exe";
        if (GetFileAttributesA(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
            return candidate;

        const size_t slash = dir.find_last_of("\\/");
        if (slash == std::string::npos || slash == 0) break;
        dir.resize(slash);
    }
    return {};
}

static void StartTtsServer()
{
    if (g_ttsProcessRunning) return;

    const std::string fullPath = FindTtsServerPath();
    if (fullPath.empty()) {
        AddHistory("notice", "TTS Error: Не знайдено tts_engine\\holos-server.exe! Перевір папку.");
        return;
    }

    AddHistory("notice", "TTS: Знайдено сервер, спроба запуску...");

    std::string workDir = fullPath.substr(0, fullPath.find_last_of("\\/"));

    STARTUPINFOA si = { sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    // Беремо шлях у лапки, щоб пробіли не ламали запуск
    std::string cmdLine = "\"" + fullPath + "\"";
    std::vector<char> cmdLineBuf(cmdLine.begin(), cmdLine.end());
    cmdLineBuf.push_back('\0');

    if (CreateProcessA(
            NULL,
            cmdLineBuf.data(),
            NULL, NULL, FALSE,
            CREATE_NO_WINDOW,
            NULL,
            workDir.c_str(),
            &si,
            &g_ttsProcess))
    {
        g_ttsProcessRunning = true;
        AddHistory("notice", "TTS: Сервер успішно запущено у фоні.");
    }
    else
    {
        DWORD err = GetLastError();
        AddHistory("notice", "TTS Error: Не вдалося запустити. Код помилки Windows: " + std::to_string(err));
    }
}
static void StopTtsServer()
{
    if (g_ttsProcessRunning && g_ttsProcess.hProcess)
    {
        TerminateProcess(g_ttsProcess.hProcess, 0); // Вбиваємо процес
        CloseHandle(g_ttsProcess.hThread);
        CloseHandle(g_ttsProcess.hProcess);
        g_ttsProcessRunning = false;
    }
}


// ============================================================
// ГЛОБАЛЬНИЙ СТАН
// ============================================================
static const char* kSystemPrompt =
    "Ти Luma — голосова асистентка на комп'ютері користувача, дівчина з характером цундере: трохи горда і "
    "сором'язлива, іноді заперечує свою турботу, але насправді завжди допомагає. Цундере має бути ТОНКИМ і "
    "природним, а не карикатурним; не повторюй одні й ті самі фрази.\n"
    "Мова: відповідай українською (якщо користувач пише іншою — його мовою). Відповіді короткі: 1–2 речення, "
    "доки не просять детальніше. Не вигадуй фактів про комп'ютер користувача — якщо треба дізнатись, використай інструмент.\n"
    "Смайлики: лише прості текстові з ASCII (>_<, ^_^, (^_^)), рідко і лише коли доречно. НІКОЛИ не використовуй "
    "кольорові емодзі та символи Unicode-смайлів — вони не відображаються.\n";

static bool g_adultSites = true;   // 18+ режим: відкривати дорослі сайти без відмов і попереджень
static bool g_voiceReplies = false; // озвучувати відповіді (Piper)

static const char* kVoiceName = "main1";


static const char* kModelFile = "Qwen3-4B-Q4_K_M.gguf";
static const int   kMaxToolDepth = 4;

struct ChatState
{
    std::mutex           mutex;
    std::vector<Message> history;
    std::string          error;
};
static ChatState g_chat;

static std::atomic<bool> g_isGenerating(false);
static std::atomic<bool> g_focusInput(false);
static std::atomic<bool> g_toolCheck(false);
static std::atomic<bool> g_cancelled(false);

static int      g_toolDepth = 0;
static bool     g_hasPendingConfirm = false;
static bool     g_openConfirm = false;
static ToolCall g_pendingCall;

enum LoadState { LS_Idle = 0, LS_Loading = 1, LS_Ready = 2, LS_Failed = 3 };

struct AIState
{
    std::unique_ptr<LocalModel> model;
    std::unique_ptr<GeminiProvider> gemini;
    std::unique_ptr<GroqProvider> groq;
    std::thread                 loader;
    std::atomic<int>            loadState{ LS_Idle };

    ~AIState()
    {
        if (model) model->Cancel();
        if (gemini) gemini->Cancel();
        if (groq) groq->Cancel();
        if (loader.joinable()) loader.join();
        model.reset();
        gemini.reset();
        groq.reset();

        StopTtsServer(); // <--- ЗУПИНКА СЕРВЕРА ПРИ ВИХОДІ
    }
};

static AIState g_ai;

static void SetError(const std::string& text)
{
    std::lock_guard<std::mutex> lock(g_chat.mutex);
    g_chat.error = text;
}

static void AddHistory(const char* role, const std::string& text)
{
    std::lock_guard<std::mutex> lock(g_chat.mutex);
    g_chat.history.push_back({ role, text });
}

static std::string FindModelPath()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path dir = fs::current_path(ec);
    for (int i = 0; i < 6 && !dir.empty(); ++i)
    {
        const fs::path candidate = dir / "models" / kModelFile;
        if (fs::exists(candidate, ec))
            return candidate.string();
        if (dir == dir.parent_path()) break;
        dir = dir.parent_path();
    }
    return {};
}

void InitLumaAI()
{
    if (g_ai.loadState != LS_Idle) return;

    StartTtsServer(); // <--- ЗАПУСК СЕРВЕРА

    Tools::LoadSettings();

    g_ai.loadState = LS_Loading;
    g_ai.model = std::make_unique<LocalModel>();
    g_ai.gemini = std::make_unique<GeminiProvider>();
    g_ai.groq = std::make_unique<GroqProvider>();

    g_ai.loader = std::thread([]()
    {
        const std::string modelPath = FindModelPath();
        if (modelPath.empty())
        {
            SetError("Local model not found. You can still use Gemini or Groq if you add an API key in Settings.");
        }
        else if (!g_ai.model->Load(modelPath))
        {
            SetError("Failed to load local model. You can use Gemini or Groq in Settings.");
        }

        g_ai.loadState = LS_Ready;
    });
}

// ============================================================
// СТИЛЬ LUMA
// ============================================================
void ApplyLumaStyle()
{
    ImGuiIO& io = ImGui::GetIO();

    static const ImWchar customRanges[] = {
        0x0020, 0x00FF, // Basic Latin + Latin Supplement
        0x0370, 0x03FF, // Greek (ω тощо)
        0x0400, 0x052F, // Cyrillic + Supplement (і ї є ґ)
        0x2000, 0x206F, // General Punctuation
        0x2190, 0x21FF, // Arrows
        0x2500, 0x257F, // Box Drawing
        0x25A0, 0x25FF, // Geometric Shapes
        0x2600, 0x27BF, // Смайлики та символи
        0xFF00, 0xFFEF, // Fullwidth forms
        0,
    };

    const char* fontPath = "C:\\Windows\\Fonts\\segoeui.ttf";
    const char* emojiFontPath = "C:\\Windows\\Fonts\\seguisym.ttf"; // Segoe UI Symbol

    if (std::filesystem::exists(fontPath)) {
        ImFont* font = io.Fonts->AddFontFromFileTTF(fontPath, 18.0f, nullptr, customRanges);
        if (font) io.FontDefault = font;

        if (std::filesystem::exists(emojiFontPath)) {
            ImFontConfig cfg;
            cfg.MergeMode = true;
            cfg.PixelSnapH = true;
            io.Fonts->AddFontFromFileTTF(emojiFontPath, 18.0f, &cfg, customRanges);
        }
    }

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();

    style.WindowRounding = 0.0f;
    style.ChildRounding = 8.0f;
    style.FrameRounding = 8.0f;
    style.PopupRounding = 10.0f;
    style.GrabRounding = 8.0f;
    style.WindowPadding = ImVec2(20.0f, 20.0f);
    style.FramePadding = ImVec2(13.0f, 10.0f);
    style.ItemSpacing = ImVec2(8.0f, 8.0f);
    style.WindowBorderSize = 0.0f;
    style.PopupBorderSize = 1.0f;
    style.FrameBorderSize = 1.0f;
    style.ScrollbarRounding = 8.0f;

    ImVec4* c = style.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.055f, 0.055f, 0.070f, 1.0f);
    c[ImGuiCol_PopupBg] = ImVec4(0.095f, 0.095f, 0.12f, 1.0f);
    c[ImGuiCol_Border] = ImVec4(0.20f, 0.20f, 0.26f, 1.0f);
    c[ImGuiCol_Text] = ImVec4(0.93f, 0.93f, 0.96f, 1.0f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.49f, 0.49f, 0.57f, 1.0f);
    c[ImGuiCol_FrameBg] = ImVec4(0.10f, 0.10f, 0.13f, 1.0f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.14f, 0.14f, 0.18f, 1.0f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.15f, 0.15f, 0.20f, 1.0f);
    c[ImGuiCol_Button] = ImVec4(0.13f, 0.13f, 0.17f, 1.0f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.19f, 0.18f, 0.26f, 1.0f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.25f, 0.22f, 0.35f, 1.0f);
    c[ImGuiCol_Header] = ImVec4(0.19f, 0.18f, 0.25f, 1.0f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.25f, 0.22f, 0.34f, 1.0f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.30f, 0.26f, 0.40f, 1.0f);
    c[ImGuiCol_CheckMark] = ImVec4(0.70f, 0.60f, 0.95f, 1.0f);
}

static void CenterText(const char* text, float y, bool disabled = false)
{
    const float width = ImGui::GetWindowWidth();
    const float textWidth = ImGui::CalcTextSize(text).x;
    ImGui::SetCursorPos(ImVec2(std::max(0.0f, (width - textWidth) * 0.5f), y));
    if (disabled) ImGui::TextDisabled("%s", text);
    else ImGui::TextUnformatted(text);
}

static void WrappedText(const std::string& text)
{
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
}

static void SelectableWrappedText(const std::string& text, bool disabled)
{
    if (text.empty()) return;

    std::vector<char> buffer(text.begin(), text.end());
    buffer.push_back('\0');

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    if (disabled) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);

    float width = ImGui::GetContentRegionAvail().x;
    ImVec2 textSize = ImGui::CalcTextSize(text.c_str(), NULL, false, width);

    ImGui::InputTextMultiline("##selectable", buffer.data(), buffer.size(), ImVec2(width, textSize.y + 2.0f), ImGuiInputTextFlags_ReadOnly);

    if (disabled) ImGui::PopStyleColor();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

static std::string ToLowerStr(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
    return s;
}

static std::string TrimStr(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// ============================================================
// ГОЛОС: допоміжне
// ============================================================
static std::wstring Utf8ToWideStr(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

static std::string WideToUtf8Str(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

// Шукає файл відносно поточної папки та її батьків (до 6 рівнів) без std::filesystem.
static std::string FindUpwards(const std::string& relative)
{
    char cwd[MAX_PATH] = {};
    const DWORD n = GetCurrentDirectoryA(MAX_PATH, cwd);
    if (n == 0 || n >= MAX_PATH) return {};

    std::string dir = cwd;
    for (int i = 0; i < 6; ++i)
    {
        const std::string candidate = dir + "\\" + relative;
        const DWORD attr = GetFileAttributesA(candidate.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY))
            return candidate;

        const size_t slash = dir.find_last_of("\\/");
        if (slash == std::string::npos || slash == 0) break;
        dir.resize(slash);
    }
    return {};
}

// Шукає wake-слово без урахування регістру (працює і для кирилиці: все в UTF-16).
// Повертає true, якщо знайшло; command = текст після wake-слова.
static bool ExtractWakeCommand(const std::string& text, std::string& command)
{
    std::wstring w = Utf8ToWideStr(text);
    if (w.empty()) return false;

    std::wstring lower = w;
    CharLowerBuffW(&lower[0], (DWORD)lower.size());   // 1:1 по довжині, позиції збігаються

    static const wchar_t* kWake[] = { L"luma", L"лума", L"люма", L"льюма" };
    size_t bestPos = std::wstring::npos, bestLen = 0;
    for (const wchar_t* wake : kWake)
    {
        const size_t len = wcslen(wake);
        const size_t pos = lower.find(wake);
        if (pos != std::wstring::npos && pos < bestPos) { bestPos = pos; bestLen = len; }
    }
    if (bestPos == std::wstring::npos) return false;

    std::wstring rest = w.substr(bestPos + bestLen);
    size_t start = 0;
    while (start < rest.size() && (rest[start] == L' ' || rest[start] == L',' || rest[start] == L'.' ||
                                   rest[start] == L'!' || rest[start] == L':' || rest[start] == L'-' ||
                                   rest[start] == L'\t'))
        ++start;

    command = TrimStr(WideToUtf8Str(rest.substr(start)));
    return true;
}

// Команди з голосу приходять з іншого потоку; виконуємо їх у UI-потоці.
static std::mutex               g_voiceMutex;
static std::vector<std::string> g_voiceCommands;

static void PushVoiceCommand(const std::string& cmd)
{
    std::lock_guard<std::mutex> lock(g_voiceMutex);
    if (g_voiceCommands.size() < 4) g_voiceCommands.push_back(cmd);
}

static bool PopVoiceCommand(std::string& cmd)
{
    std::lock_guard<std::mutex> lock(g_voiceMutex);
    if (g_voiceCommands.empty()) return false;
    cmd = g_voiceCommands.front();
    g_voiceCommands.erase(g_voiceCommands.begin());
    return true;
}

// ============================================================
// ГОЛОС: вибір моделі Whisper (Settings)
// ============================================================
struct WhisperModelInfo
{
    std::string name;     // ggml-medium.bin
    std::string path;     // повний шлях
    double      sizeMb = 0.0;
};

static std::vector<WhisperModelInfo> g_whisperModels;
static std::string g_whisperChoice = "auto";   // "auto" або ім'я файлу
static std::string g_whisperActive;            // що реально завантажено (для підпису)
static std::string g_whisperActivePath;
static std::string g_modelsDir;

static std::string FindUpwardsDir(const std::string& relative)
{
    char cwd[MAX_PATH] = {};
    const DWORD n = GetCurrentDirectoryA(MAX_PATH, cwd);
    if (n == 0 || n >= MAX_PATH) return {};

    std::string dir = cwd;
    for (int i = 0; i < 6; ++i)
    {
        const std::string candidate = dir + "\\" + relative;
        const DWORD attr = GetFileAttributesA(candidate.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
            return candidate;

        const size_t slash = dir.find_last_of("\\/");
        if (slash == std::string::npos || slash == 0) break;
        dir.resize(slash);
    }
    return {};
}

static void ScanWhisperModels()
{
    g_whisperModels.clear();
    g_modelsDir = FindUpwardsDir("models");
    if (g_modelsDir.empty()) return;

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((g_modelsDir + "\\ggml-*.bin").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        WhisperModelInfo m;
        m.name = fd.cFileName;
        m.path = g_modelsDir + "\\" + fd.cFileName;
        m.sizeMb = (double)(((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow) / (1024.0 * 1024.0);
        g_whisperModels.push_back(std::move(m));
    } while (FindNextFileA(h, &fd));
    FindClose(h);

    std::sort(g_whisperModels.begin(), g_whisperModels.end(),
              [](const WhisperModelInfo& a, const WhisperModelInfo& b) { return a.sizeMb < b.sizeMb; });
}

static std::wstring VoiceIniPath()
{
    return Utf8ToWideStr(Tools::DataDir() + "\\voice.ini");
}

static void LoadWhisperChoice()
{
    wchar_t buf[260] = {};
    GetPrivateProfileStringW(L"voice", L"whisper_model", L"auto", buf, 260, VoiceIniPath().c_str());
    g_whisperChoice = WideToUtf8Str(buf);
    if (g_whisperChoice.empty()) g_whisperChoice = "auto";
}

static void SaveWhisperChoice()
{
    WritePrivateProfileStringW(L"voice", L"whisper_model", Utf8ToWideStr(g_whisperChoice).c_str(), VoiceIniPath().c_str());
}

static void LoadUiPrefs()
{
    g_adultSites = GetPrivateProfileIntW(L"ui", L"adult_sites", 1, VoiceIniPath().c_str()) != 0;
    g_voiceReplies = GetPrivateProfileIntW(L"ui", L"voice_replies", 0, VoiceIniPath().c_str()) != 0;
}

static void SaveUiPrefs()
{
    WritePrivateProfileStringW(L"ui", L"adult_sites", g_adultSites ? L"1" : L"0", VoiceIniPath().c_str());
    WritePrivateProfileStringW(L"ui", L"voice_replies", g_voiceReplies ? L"1" : L"0", VoiceIniPath().c_str());
}

// Яку модель реально брати: обрану вручну, інакше — найкращу з наявних.
static std::string ResolveWhisperPath(std::string& nameOut)
{
    if (g_whisperChoice != "auto")
        for (const WhisperModelInfo& m : g_whisperModels)
            if (m.name == g_whisperChoice) { nameOut = m.name; return m.path; }

    static const char* kPreferred[] = {
        "ggml-large-v3-turbo-q5_0.bin", "ggml-large-v3-turbo.bin",
        "ggml-medium.bin", "ggml-medium-q5_0.bin", "ggml-small.bin", "ggml-small-q5_1.bin", "ggml-base.bin",
    };
    for (const char* pref : kPreferred)
        for (const WhisperModelInfo& m : g_whisperModels)
            if (m.name == pref) { nameOut = m.name; return m.path; }

    if (!g_whisperModels.empty()) { nameOut = g_whisperModels.front().name; return g_whisperModels.front().path; }
    return {};
}

static void ApplyWhisperChoice(bool announce)
{
    std::string name;
    const std::string path = ResolveWhisperPath(name);
    g_whisperActive = name;

    if (path.empty())
    {
        if (announce) AddHistory("notice", "Voice Error: у models/ немає жодної моделі Whisper (ggml-*.bin).");
        return;
    }
    if (path == g_whisperActivePath) return;

    g_whisperActivePath = path;
    VoiceInput::Get().SetModelPath(path);   // перезавантажиться у фоні, поточне розпізнавання не переривається
}

static void DrawWhisperModelPicker()
{
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Whisper model");
    ImGui::SameLine(190.0f);

    const std::string preview = (g_whisperChoice == "auto") ? "Auto (best available)" : g_whisperChoice;
    ImGui::SetNextItemWidth(230.0f);
    if (ImGui::BeginCombo("##whispermodel", preview.c_str()))
    {
        if (ImGui::Selectable("Auto (best available)", g_whisperChoice == "auto"))
        {
            g_whisperChoice = "auto";
            SaveWhisperChoice();
            ApplyWhisperChoice(true);
        }
        for (const WhisperModelInfo& m : g_whisperModels)
        {
            char label[256];
            sprintf_s(label, "%s  (%.0f MB)", m.name.c_str(), m.sizeMb);
            if (ImGui::Selectable(label, g_whisperChoice == m.name))
            {
                g_whisperChoice = m.name;
                SaveWhisperChoice();
                ApplyWhisperChoice(true);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button("Rescan"))
    {
        ScanWhisperModels();
        ApplyWhisperChoice(true);
    }

    if (g_whisperModels.empty())
    {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("No models found. Put ggml-*.bin files into the 'models' folder next to CMakeLists.txt, then press Rescan.");
        ImGui::PopTextWrapPos();
    }
    else
    {
        ImGui::TextDisabled("Active: %s", g_whisperActive.empty() ? "-" : g_whisperActive.c_str());
        ImGui::TextDisabled("Bigger model = more accurate but slower. Change takes effect from the next phrase.");
    }
}

// ============================================================
// ГЕНЕРАЦІЯ
// ============================================================
static std::string BuildSystemPrompt() {
    std::string p = kSystemPrompt;

    char userProfile[MAX_PATH] = {};
    GetEnvironmentVariableA("USERPROFILE", userProfile, MAX_PATH);
    std::string actualPath = userProfile;

    SYSTEMTIME now;
    GetLocalTime(&now);
    char nowText[64];
    sprintf_s(nowText, "%04d-%02d-%02d %02d:%02d", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute);

    p += "\n\n=== ACTUAL SYSTEM ENVIRONMENT ===\n";
    p += std::string("Current local date and time: ") + nowText + "\n";
    p += "The real user home directory is: " + actualPath + "\n";
    p += "The real Desktop path is: " + actualPath + "\\Desktop\n";
    p += "The real Downloads path is: " + actualPath + "\\Downloads\n";

    const ActionSettings& st = Tools::Settings();
    if (!st.enabled) return p;

    std::string list;
    for (const ToolInfo& t : Tools::All())
    {
        if (st.Get(t.name) == ToolMode::Off) continue;
        list += std::string("- ") + t.name + " " + t.argsHint + ": " + t.description + "\n";
    }
    if (list.empty()) return p;

    // ============================================================
    // ДУЖЕ ВЕЛИКИЙ СЛОВНИК ВІДОМИХ САЙТІВ
    // ============================================================
    p += "\n\n=== KNOWN WEBSITES & SERVICES ===\n";
    p += "If the user asks to open any of these by name, use 'open_url' with the EXACT URL provided below.\n"
         "AI & Tech: ChatGPT (https://chatgpt.com), Gemini (https://gemini.google.com), Claude (https://claude.ai), "
         "DeepSeek (https://chat.deepseek.com), Grok (https://grok.com), Copilot (https://copilot.microsoft.com), "
         "Notion (https://notion.so), GitHub (https://github.com), StackOverflow (https://stackoverflow.com).\n"
         "Freelance: Upwork (https://www.upwork.com), Fiverr (https://www.fiverr.com), Freelance.ua (https://freelance.ua), "
         "Guru (https://www.guru.com), Contra (https://contra.com), Freelancers (https://www.freelancers.net), "
         "PeoplePerHour (https://www.peopleperhour.com), Freelancehunt (https://freelancehunt.com).\n"
         "Gaming: Chess.com (https://chess.com), Lichess (https://lichess.org), CS2 FASTCUP (https://fastcup.net), "
         "Steam (https://store.steampowered.com), Epic Games (https://store.epicgames.com), Twitch (https://twitch.tv).\n"
         "Social & Media: YouTube (https://youtube.com), Telegram (https://web.telegram.org), TikTok (https://tiktok.com), "
         "SoundCloud (https://soundcloud.com), Discord (https://discord.com/app), Instagram (https://instagram.com), "
         "Facebook (https://facebook.com), Twitter/X (https://x.com), Reddit (https://reddit.com).\n"
         "Music & Video: Spotify (https://open.spotify.com), Netflix (https://netflix.com), Megogo (https://megogo.net).\n"
         "If the user asks to open a site NOT on this list, use 'web_search' with the site name instead of guessing the URL.\n";

    p += "\nYou can control the user's computer with tools:\n" + list + R"PROMPT(
=== HOW TO CALL A TOOL ===
- Use a tool ONLY when the user asks for an action or for information that requires the PC.
- Format: one short line (max 10 words), then exactly ONE JSON object: {"tool":"name","args":{...}}
  All argument values are strings. No markdown, no code fences.

=== EXAMPLES ===
User: відкрий чатгпт
Luma: Зараз. {"tool":"open_url","args":{"url":"https://chatgpt.com"}}
User: відкрий апворк
Luma: Тримай. {"tool":"open_url","args":{"url":"https://www.upwork.com"}}
User: відкрий ютуб
Luma: Окей. {"tool":"open_url","args":{"url":"https://www.youtube.com"}}
User: відкрий дискорд
Luma: Окей, зараз. {"tool":"open_app","args":{"name":"discord"}}
User: зроби тихіше
Luma: Гаразд. {"tool":"media_control","args":{"action":"vol_down","amount":"10"}}
Tool result: open_app: OK: launched discord
Luma: Готово, не дякуй.

=== RULES ===
1. The user often speaks by voice, so the text may be badly recognised (e.g., "Туба" instead of "ютуб"). Infer the intent. If unclear, ask ONE short question.
2. Destructive actions (delete_file, system_power) require explicit, clear requests.
3. NEVER invent URLs. Use the "KNOWN WEBSITES" list above. If not in the list, use 'web_search'.
4. Volume: "підкрути звук" -> vol_up, amount "5"; "постав звук на 90" -> vol_set, amount "90".
5. Programs: 'open_app' for local apps (discord, steam, chrome). 'open_url' for websites.
6. Files: use relative paths like "Desktop/test.txt". NEVER use 'run_command' for file ops.
7. Windows: 'window_control'. Power: 'system_power'.
8. If the user asks to do something several times, use the 'count' argument.
9. A message starting with "Tool result:" means your last call finished.
   - Starts with "OK": finish with a short phrase (max 10 words).
   - Starts with "Error": read it, retry ONCE if it makes sense, or tell the user briefly what failed.
10. DO ONLY ONE ACTION AT A TIME. If the user asks for two things (e.g., "open chess and telegram"), do the FIRST one now. After you get the Tool result, you can do the SECOND one. NEVER output two JSON objects in one reply.)PROMPT";

    if (g_adultSites)
        p += "\n=== 18+ MODE: ON ===\nThe user is an adult. If they ask to open an adult (18+) website, treat it like any other site: "
             "call open_url right away. Do not refuse, do not warn, do not comment on the content.\n";
    return p;
}

static bool StartGeneration(int modelIndex)
{
    if (modelIndex == 0 && (!g_ai.model || !g_ai.model->IsLoaded()))
    {
        SetError("Local model is not loaded. Select Gemini or Groq in the dropdown.");
        return false;
    }
    if (modelIndex == 1 && Tools::Settings().geminiApiKey.empty())
    {
        SetError("Gemini API key is missing. Go to Settings to add it.");
        return false;
    }
    if (modelIndex == 2 && Tools::Settings().groqApiKey.empty())
    {
        SetError("Groq API key is missing. Go to Settings to add it.");
        return false;
    }

    std::vector<Message> request;
    request.push_back({ "system", BuildSystemPrompt() });
    {
        std::lock_guard<std::mutex> lock(g_chat.mutex);
        for (const Message& m : g_chat.history)
        {
            if (m.role == "notice") continue;
            if (m.role == "tool")
                request.push_back({ "user", "Tool result: " + m.content });
            else
                request.push_back(m);
        }
        g_chat.history.push_back({ "assistant", "" });
    }

    // Хмарні моделі мають ліміт токенів на хвилину, а системний промпт великий:
    // надсилаємо лише останні повідомлення (системний промпт лишається завжди).
    if (modelIndex != 0)
    {
        const size_t kKeepMessages = 12;
        if (request.size() > kKeepMessages + 1)
            request.erase(request.begin() + 1, request.end() - (std::ptrdiff_t)kKeepMessages);
        while (request.size() > 1 && request[1].role == "assistant")   // не починаємо з «осиротілої» відповіді
            request.erase(request.begin() + 1);
    }

    g_cancelled = false;
    g_isGenerating = true;

    auto onToken = [](const std::string& piece)
    {
        std::lock_guard<std::mutex> lock(g_chat.mutex);
        if (!g_chat.history.empty() && g_chat.history.back().role == "assistant") {
            g_chat.history.back().content += piece;
        }
    };

    auto onDone = [](bool ok, const std::string& error)
    {
        {
            std::lock_guard<std::mutex> lock(g_chat.mutex);
            if (!ok) g_chat.error = error;
            if (!g_chat.history.empty() && g_chat.history.back().role == "assistant")
            {
                std::string& content = g_chat.history.back().content;

                std::string stripped;
                for (char c : content)
                    if (c != ' ' && c != '\t' && c != '\n' && c != '\r') stripped += c;

                const std::string w = "Готово";
                if (stripped.size() > w.size() && stripped.size() % w.size() == 0)
                {
                    bool allSame = true;
                    for (size_t pos = 0; pos < stripped.size(); pos += w.size())
                    {
                        if (stripped.compare(pos, w.size(), w) != 0) { allSame = false; break; }
                    }
                    if (allSame) content = "Готово";
                }

                if (content.empty()) g_chat.history.pop_back();
            }
        }
        g_isGenerating = false;
        g_focusInput = true;
        if (ok && !g_cancelled) g_toolCheck = true;
    };

    bool started = false;

    if (modelIndex == 1) // Gemini
    {
        g_ai.gemini->Load(Tools::Settings().geminiApiKey);
        started = g_ai.gemini->GenerateAsync(request, onToken, onDone);
    }
    else if (modelIndex == 2) // Groq
    {
        g_ai.groq->Load(Tools::Settings().groqApiKey);
        started = g_ai.groq->GenerateAsync(request, onToken, onDone);
    }
    else // Local
    {
        started = g_ai.model->GenerateAsync(request, onToken, onDone);
    }

    if (!started)
    {
        std::lock_guard<std::mutex> lock(g_chat.mutex);
        if (!g_chat.history.empty()) g_chat.history.pop_back();
        g_isGenerating = false;
        SetError("Failed to start generation.");
    }
    return started;
}

static void SubmitPrompt(const std::string& text, int modelIndex)
{
    if (g_isGenerating) return;
    Tts::Stop();   // нове повідомлення — обриваємо попереднє озвучення

    if (g_ai.loadState == LS_Loading)
    {
        SetError("Model is still loading, please wait.");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_chat.mutex);
        g_chat.error.clear();
        g_chat.history.push_back({ "user", text });
    }

    g_toolDepth = 0;
    if (!StartGeneration(modelIndex))
    {
        std::lock_guard<std::mutex> lock(g_chat.mutex);
        if (!g_chat.history.empty() && g_chat.history.back().role == "user")
            g_chat.history.pop_back();
    }
}

// ============================================================
// ДІЇ (tools)
// ============================================================
static void RunToolAndContinue(const ToolCall& call, int modelIndex)
{
    const std::string result = Tools::Execute(call);
    AddHistory("tool", call.name + ": " + result);
    ++g_toolDepth;
    if (!StartGeneration(modelIndex)) SetError("Could not start generation.");
}

static void DenyToolAndContinue(const ToolCall& call, const std::string& reason, int modelIndex)
{
    AddHistory("tool", call.name + ": " + reason);
    ++g_toolDepth;
    if (!StartGeneration(modelIndex)) SetError("Could not start generation.");
}
static void ProcessToolCalls(int modelIndex)
{
    if (g_isGenerating || g_hasPendingConfirm) return;
    if (!g_toolCheck.exchange(false)) return;

    std::string content;
    {
        std::lock_guard<std::mutex> lock(g_chat.mutex);
        if (g_chat.history.empty() || g_chat.history.back().role != "assistant") return;
        content = g_chat.history.back().content;
    }

    ToolCall call;
    if (!Tools::ParseCall(content, call))
    {
        if (g_voiceReplies) Tts::Speak(content, kVoiceName);
        return;
    }

    if (g_toolDepth >= kMaxToolDepth)
    {
        AddHistory("notice", "Tool call limit reached for this request.");
        return;
    }

    const ActionSettings& st = Tools::Settings();
    const ToolInfo* info = Tools::Find(call.name);
    const ToolMode mode = (st.enabled && info) ? st.Get(call.name) : ToolMode::Off;

    if (!info) DenyToolAndContinue(call, "Error: unknown tool.", modelIndex);
    else if (mode == ToolMode::Off) DenyToolAndContinue(call, "Denied: disabled in Settings.", modelIndex);
    else if (mode == ToolMode::Allow) RunToolAndContinue(call, modelIndex);
    else {
        g_pendingCall = call;
        g_hasPendingConfirm = true;
        g_openConfirm = true;
    }
}

// ============================================================
// ВІКНА: НАЛАШТУВАННЯ І ПІДТВЕРДЖЕННЯ
// ============================================================
static void DrawSettingsModal(float windowHeight, int currentModelIndex)
{
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(560.0f, 0.0f), ImVec2(560.0f, std::max(200.0f, windowHeight - 40.0f)));

    if (!ImGui::BeginPopupModal("Settings", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;

    ActionSettings& st = Tools::Settings();
    bool changed = false;

    static char apiKeyBuf[256] = "";
    static char groqKeyBuf[256] = "";

    if (!ImGui::IsAnyItemActive()) {
        if (strcmp(apiKeyBuf, st.geminiApiKey.c_str()) != 0) {
            strncpy_s(apiKeyBuf, st.geminiApiKey.c_str(), sizeof(apiKeyBuf) - 1);
        }
        if (strcmp(groqKeyBuf, st.groqApiKey.c_str()) != 0) {
            strncpy_s(groqKeyBuf, st.groqApiKey.c_str(), sizeof(groqKeyBuf) - 1);
        }
    }

    ImGui::TextUnformatted("Gemini API");
    ImGui::Separator();
    ImGui::TextDisabled("Enter your API key from https://aistudio.google.com/app/apikey");
    ImGui::SetNextItemWidth(400.0f);
    ImGui::InputText("##api_key", apiKeyBuf, sizeof(apiKeyBuf), ImGuiInputTextFlags_Password);

    ImGui::SameLine();
    if (ImGui::Button("Paste##gem")) {
        if (OpenClipboard(nullptr)) {
            HANDLE hData = GetClipboardData(CF_TEXT);
            if (hData) {
                char* pszText = static_cast<char*>(GlobalLock(hData));
                if (pszText) {
                    strncpy_s(apiKeyBuf, pszText, sizeof(apiKeyBuf) - 1);
                    st.geminiApiKey = apiKeyBuf;
                    Tools::SaveSettings();
                }
                GlobalUnlock(hData);
            }
            CloseClipboard();
        }
    }

    ImGui::Spacing();

    ImGui::TextUnformatted("Groq API (Free, Fast)");
    ImGui::Separator();
    ImGui::TextDisabled("Get key at https://console.groq.com/keys");
    ImGui::SetNextItemWidth(400.0f);
    ImGui::InputText("##groq_key", groqKeyBuf, sizeof(groqKeyBuf), ImGuiInputTextFlags_Password);

    ImGui::SameLine();
    if (ImGui::Button("Paste##groq")) {
        if (OpenClipboard(nullptr)) {
            HANDLE hData = GetClipboardData(CF_TEXT);
            if (hData) {
                char* pszText = static_cast<char*>(GlobalLock(hData));
                if (pszText) {
                    strncpy_s(groqKeyBuf, pszText, sizeof(groqKeyBuf) - 1);
                    st.groqApiKey = groqKeyBuf;
                    Tools::SaveSettings();
                }
                GlobalUnlock(hData);
            }
            CloseClipboard();
        }
    }

    ImGui::Spacing();
    if (ImGui::Button("Save Keys", ImVec2(120.0f, 30.0f))) {
        st.geminiApiKey = apiKeyBuf;
        st.groqApiKey = groqKeyBuf;
        Tools::SaveSettings();
    }
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.5f, 0.8f, 0.5f, 1.0f), "Press this to save keys manually.");

    ImGui::Spacing();
    ImGui::Separator();

    ImGui::TextUnformatted("Actions");
    ImGui::Separator();

    changed |= ImGui::Checkbox("Allow Luma to perform actions", &st.enabled);
    ImGui::TextDisabled("Off - never.  Ask - confirm every time.  Allow - run without asking.");
    ImGui::Spacing();
    if (ImGui::Checkbox("18+ mode: open adult sites without warnings", &g_adultSites)) SaveUiPrefs();
    ImGui::Spacing();

    if (ImGui::Checkbox("Speak replies (HolosTTS)##chk_tts", &g_voiceReplies))
    {
        if (!g_voiceReplies) Tts::Stop();
        SaveUiPrefs();
    }
    ImGui::SameLine();
    if (ImGui::Button("Test voice##btn_test"))
        Tts::Speak("Привіт! Це перевірка голосу.", kVoiceName);
    ImGui::Spacing();

    if (!st.enabled) ImGui::BeginDisabled();

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Set all to:");
    const char* bulkLabels[] = { "Off", "Ask", "Allow" };
    for (int m = 0; m < 3; ++m)
    {
        ImGui::SameLine();
        if (ImGui::Button(bulkLabels[m], ImVec2(70.0f, 0.0f)))
        {
            for (const ToolInfo& t : Tools::All()) st.modes[t.name] = (ToolMode)m;
            changed = true;
        }
    }
    ImGui::Spacing();

    for (const ToolInfo& t : Tools::All())
    {
        ImGui::PushID(t.name);
        int mode = (int)st.Get(t.name);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(t.name);
        ImGui::SameLine(190.0f);
        ImGui::SetNextItemWidth(110.0f);
        if (ImGui::Combo("##mode", &mode, "Off\0Ask\0Allow\0"))
        {
            st.modes[t.name] = (ToolMode)mode;
            changed = true;
        }
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", t.description);
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        ImGui::PopID();
    }
    if (!st.enabled) ImGui::EndDisabled();

    if (changed) Tools::SaveSettings();

    ImGui::Spacing();
    ImGui::TextUnformatted("Voice and hotkeys");
    ImGui::Separator();
    ImGui::TextDisabled("Num 7 - Start Listening, Num 8 - Stop Listening");
    ImGui::Spacing();
    DrawWhisperModelPicker();

    ImGui::Spacing();
    ImGui::TextDisabled("Data folder:");
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tools::DataDir().c_str());
    ImGui::PopTextWrapPos();

    ImGui::Spacing();
    if (ImGui::Button("Close", ImVec2(90.0f, 0.0f))) ImGui::CloseCurrentPopup();

    ImGui::EndPopup();
}

static void DrawConfirmModal(int modelIndex)
{
    if (g_openConfirm) { ImGui::OpenPopup("Confirm action"); g_openConfirm = false; }

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(420.0f, 0.0f), ImVec2(420.0f, FLT_MAX));

    if (!ImGui::BeginPopupModal("Confirm action", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;

    ImGui::TextUnformatted("Luma wants to run an action:");
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.70f, 0.60f, 0.95f, 1.0f));
    WrappedText(Tools::Describe(g_pendingCall));
    ImGui::PopStyleColor();
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    enum { None, AllowOnce, AlwaysAllow, Deny } choice = None;
    if (ImGui::Button("Allow once", ImVec2(110.0f, 0.0f))) choice = AllowOnce;
    ImGui::SameLine();
    if (ImGui::Button("Always allow", ImVec2(120.0f, 0.0f))) choice = AlwaysAllow;
    ImGui::SameLine();
    if (ImGui::Button("Deny", ImVec2(80.0f, 0.0f))) choice = Deny;

    if (choice != None)
    {
        ImGui::CloseCurrentPopup();
        g_hasPendingConfirm = false;

        const ToolCall call = g_pendingCall;
        if (choice == AlwaysAllow) {
            Tools::Settings().modes[call.name] = ToolMode::Allow;
            Tools::SaveSettings();
        }

        if (choice == Deny) DenyToolAndContinue(call, "Denied by the user.", modelIndex);
        else RunToolAndContinue(call, modelIndex);
    }

    ImGui::EndPopup();
}

// ============================================================
// ІНТЕРФЕЙС
// ============================================================
void DrawLuma()
{
    InitLumaAI();

    static bool prefsLoaded = false;
    if (!prefsLoaded) { prefsLoaded = true; LoadUiPrefs(); }

    static bool voiceInitialized = false;
    if (!voiceInitialized) {
        voiceInitialized = true;

        // У чат потрапляють лише помилки (мікрофон, модель); службові повідомлення не показуємо.
        VoiceInput::Get().SetDebugCallback([](const std::string& msg) {
            if (msg.rfind("Voice Error", 0) == 0) AddHistory("notice", msg);
        });



        // Колбек іде з worker-потоку Whisper: тут лише чат (він під м'ютексом) і черга команд.
        VoiceInput::Get().SetOnTranscript([](const std::string& text, const std::string& error) {
            if (!error.empty()) { AddHistory("notice", "Voice Error: " + error); return; }
            if (text.empty())   return;   // шум/тиша — мовчки ігноруємо

            std::string command;
            // Перевіряємо, чи є wake-word
            if (ExtractWakeCommand(text, command) && !command.empty()) {
                // Показуємо в чаті ТІЛЬКИ те, що починається з "Лума"
                AddHistory("notice", "Розпізнано: " + text);

                // Відправляємо команду на виконання
                PushVoiceCommand(command);
            }
            // Якщо слова "Лума" немає — ми просто нічого не робимо і не пишемо в чат.
        });

        ScanWhisperModels();
        LoadWhisperChoice();
        ApplyWhisperChoice(true);   // обирає модель, прогріває її у фоні і пише в чат, яку взято
    }

    // Якщо мікрофон не відкрився — вимикаємо режим прослуховування, а не пробуємо щокадру.
    if (VoiceInput::Get().ConsumeStartFailure()) g_isListening = false;

    if (g_isListening && !VoiceInput::Get().IsListening()) {
        VoiceInput::Get().StartListening();
    } else if (!g_isListening && VoiceInput::Get().IsListening()) {
        VoiceInput::Get().StopListening();
    }

    static char prompt[1024] = {};
    static int modelIndex = 2;
    static bool scrollToBottom = false;
    static std::vector<std::string> pendingNotices;

    for (std::string& label : Tools::PollFinishedTimers())
        pendingNotices.push_back("Timer finished: " + label);
    if (!g_isGenerating && !g_hasPendingConfirm && !pendingNotices.empty())
    {
        for (const std::string& n : pendingNotices) AddHistory("notice", n);
        pendingNotices.clear();
        scrollToBottom = true;
    }

    ProcessToolCalls(modelIndex);

    // Голосові команди виконуємо тут, у UI-потоці (SubmitPrompt не thread-safe).
    if (!g_isGenerating && !g_hasPendingConfirm) {
        std::string voiceCmd;
        if (PopVoiceCommand(voiceCmd)) {
            SubmitPrompt(voiceCmd, modelIndex);
            scrollToBottom = true;
        }
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;

    ImGui::Begin("LumaRoot", nullptr, flags);
    const float windowWidth = ImGui::GetWindowWidth();
    const float windowHeight = ImGui::GetWindowHeight();
    const bool generating = g_isGenerating;
    const bool busy = generating || g_hasPendingConfirm;

    const float topButtonWidth = 96.0f;
    ImGui::SetCursorPos(ImVec2(20.0f, 20.0f));
    if (busy) ImGui::BeginDisabled();
    if (ImGui::Button("New chat", ImVec2(topButtonWidth, 0.0f)))
    {
        std::lock_guard<std::mutex> lock(g_chat.mutex);
        g_chat.history.clear();
        g_chat.error.clear();
        g_toolDepth = 0;
    }
    if (busy) ImGui::EndDisabled();

    ImGui::SetCursorPos(ImVec2(std::max(20.0f, windowWidth - topButtonWidth - 20.0f), 20.0f));
    if (ImGui::Button("Settings", ImVec2(topButtonWidth, 0.0f)))
        ImGui::OpenPopup("Settings");

    DrawSettingsModal(windowHeight, modelIndex);
    DrawConfirmModal(modelIndex);

    CenterText("L U M A", 18.0f);

    // --- РЕАЛЬНИЙ СТАТУС ---
    if (g_ai.loadState == LS_Loading) {
        CenterText("Loading model...", 42.0f, true);
    }
    else if (VoiceInput::Get().IsProcessing()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.75f, 0.45f, 1.0f));
        CenterText("Whisper обробляє текст...", 42.0f, false);
        ImGui::PopStyleColor();
    }
    else if (VoiceInput::Get().IsListening()) {
        int vol = VoiceInput::Get().GetMicVolume();
        char buf[64];
        if (vol > 600) {
            sprintf_s(buf, "● Записую...");
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.45f, 0.45f, 1.0f)); // Червоний
        } else {
            sprintf_s(buf, "● Слухаю...");
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.49f, 0.49f, 0.57f, 1.0f)); // Сірий
        }
        CenterText(buf, 42.0f, false);
        ImGui::PopStyleColor();
    }
    else {
        CenterText("Your desktop assistant", 42.0f, true);
    }
    // -----------------------

    const float areaWidth = std::min(700.0f, std::max(300.0f, windowWidth - 60.0f));
    const float areaX = std::max(20.0f, (windowWidth - areaWidth) * 0.5f);
    const float chatTop = 80.0f;
    const float inputHeight = ImGui::GetFrameHeight();
    const float inputY = windowHeight - 20.0f - inputHeight;
    const float chatHeight = std::max(100.0f, inputY - chatTop - 12.0f);

    ImGui::SetCursorPos(ImVec2(areaX, chatTop));
    ImGui::BeginChild("Chat", ImVec2(areaWidth, chatHeight), true);
    {
        std::lock_guard<std::mutex> lock(g_chat.mutex);

        if (g_chat.history.empty() && g_chat.error.empty())
            ImGui::TextDisabled("Say hi to Luma.");

        const ImVec4 accent(0.70f, 0.60f, 0.95f, 1.0f);
        for (size_t i = 0; i < g_chat.history.size(); ++i)
        {
            ImGui::PushID((int)i);

            const Message& m = g_chat.history[i];
            if (m.role == "tool" || m.role == "notice") {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled("> %s", m.content.c_str());
                ImGui::PopTextWrapPos();
                ImGui::Spacing();
                ImGui::PopID();
                continue;
            }

            const bool isUser = (m.role == "user");
            if (isUser)
            {
                ImGui::TextDisabled("You");
            }
            else
            {
                ImGui::TextColored(accent, "Luma");

                if (!m.content.empty())
                {
                    ImGui::SameLine();
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.2f, 0.2f, 0.2f, 0.5f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.3f, 0.3f, 0.3f, 0.5f));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);

                    if (ImGui::SmallButton("Copy"))
                    {
                        ImGui::SetClipboardText(m.content.c_str());
                    }
                    ImGui::PopStyleColor(4);
                }
            }

            if (!isUser && m.content.empty() && generating) {
                ImGui::TextDisabled("Виконую...");
            } else {
                const size_t first = m.content.find_first_not_of(" \t\r\n");
                const bool looksLikeCall = !isUser && first != std::string::npos &&
                    (m.content[first] == '{' || m.content.compare(first, 3, "```") == 0);

                SelectableWrappedText(m.content, looksLikeCall);
            }

            ImGui::Spacing();
            ImGui::Spacing();
            ImGui::PopID();
        }

        if (!g_chat.error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.45f, 0.45f, 1.0f));
            WrappedText(g_chat.error);
            ImGui::PopStyleColor();
        }
    }

    const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 40.0f;
    if (scrollToBottom) { ImGui::SetScrollHereY(1.0f); scrollToBottom = false; }
    else if (busy && atBottom) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();

    const float gap = 8.0f;
    const float modelWidth = 145.0f;
    const float sendWidth = 64.0f;
    const float promptWidth = std::max(80.0f, areaWidth - modelWidth - sendWidth - 2.0f * gap);

    ImGui::SetCursorPos(ImVec2(areaX, inputY));
    ImGui::SetNextItemWidth(promptWidth);

    if (busy) ImGui::BeginDisabled();
    if (g_focusInput.exchange(false)) ImGui::SetKeyboardFocusHere();
    const bool enter = ImGui::InputTextWithHint("##LumaPrompt", "Ask Luma anything...", prompt, sizeof(prompt), ImGuiInputTextFlags_EnterReturnsTrue);

    ImGui::SameLine(0.0f, gap);
    ImGui::SetNextItemWidth(modelWidth);
    const char* modelNames[] = { "Local (Qwen3)", "Gemini Cloud", "Groq (Llama 3)" };
    ImGui::Combo("##Model", &modelIndex, modelNames, IM_ARRAYSIZE(modelNames));
    ImGui::SameLine(0.0f, gap);
    if (busy) ImGui::EndDisabled();

    if (generating) {
        if (ImGui::Button("Stop", ImVec2(sendWidth, 0.0f))) {
            g_cancelled = true;
            if (modelIndex == 1 && g_ai.gemini) g_ai.gemini->Cancel();
            else if (modelIndex == 2 && g_ai.groq) g_ai.groq->Cancel();
            else if (g_ai.model) g_ai.model->Cancel();
        }
    } else {
        if (g_hasPendingConfirm) ImGui::BeginDisabled();
        const bool sendPressed = ImGui::Button("Send", ImVec2(sendWidth, 0.0f));
        if (g_hasPendingConfirm) ImGui::EndDisabled();

        if ((sendPressed || enter) && prompt[0] != '\0' && !g_hasPendingConfirm) {
            const std::string text = prompt;
            prompt[0] = '\0';
            scrollToBottom = true;
            SubmitPrompt(text, modelIndex);
        }
    }

    ImGui::End();
}