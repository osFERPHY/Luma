#include "chat/chat_controller.h"
#include "chat/intent_router.h"
#include "llm/gemini_provider.h"
#include "llm/groq_provider.h"
#include "settings/prefs.h"
#include "util/text_utils.h"   // тягне windows.h

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <thread>

namespace Chat
{
namespace
{
    // ============================================================
    // КОНСТАНТИ І СТАН
    // ============================================================
    const char* kSystemPrompt =
        "Ти Luma — голосова асистентка на комп'ютері користувача, дівчина з характером цундере: трохи горда і "
        "сором'язлива, іноді заперечує свою турботу, але насправді завжди допомагає. Цундере має бути ТОНКИМ і "
        "природним, а не карикатурним; не повторюй одні й ті самі фрази.\n"
        "Мова: відповідай українською (якщо користувач пише іншою — його мовою). Відповіді короткі: 1–2 речення, "
        "доки не просять детальніше. Не вигадуй фактів про комп'ютер користувача — якщо треба дізнатись, використай інструмент.\n"
        "Смайлики: лише прості текстові з ASCII (>_<, ^_^, (^_^)), рідко і лише коли доречно. НІКОЛИ не використовуй "
        "кольорові емодзі та символи Unicode-смайлів — вони не відображаються.\n";

    const char* kModelFile    = "Qwen3-4B-Q4_K_M.gguf";
    const int   kMaxToolDepth = 4;

    std::atomic<bool> g_isGenerating(false);
    std::atomic<bool> g_focusInput(false);
    std::atomic<bool> g_toolCheck(false);
    std::atomic<bool> g_cancelled(false);

    int      g_toolDepth = 0;
    bool     g_hasPendingConfirm = false;
    bool     g_openConfirm = false;
    ToolCall g_pendingCall;

    enum LoadState { LS_Idle = 0, LS_Loading = 1, LS_Ready = 2, LS_Failed = 3 };

    struct AIState
    {
        std::unique_ptr<LocalModel>     model;
        std::unique_ptr<GeminiProvider> gemini;
        std::unique_ptr<GroqProvider>   groq;
        std::thread                     loader;
        std::atomic<int>                loadState{ LS_Idle };

        ~AIState()
        {
            if (model)  model->Cancel();
            if (gemini) gemini->Cancel();
            if (groq)   groq->Cancel();
            if (loader.joinable()) loader.join();
            model.reset();
            gemini.reset();
            groq.reset();
        }
    };
    AIState g_ai;

    std::string FindModelPath()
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

    // ============================================================
    // СИСТЕМНИЙ ПРОМПТ
    // ============================================================
    std::string BuildSystemPrompt()
    {
        std::string p = kSystemPrompt;

        char userProfile[MAX_PATH] = {};
        GetEnvironmentVariableA("USERPROFILE", userProfile, MAX_PATH);
        const std::string home = userProfile;

        SYSTEMTIME now;
        GetLocalTime(&now);
        char nowText[64];
        sprintf_s(nowText, "%04d-%02d-%02d %02d:%02d", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute);

        p += "\n\n=== ACTUAL SYSTEM ENVIRONMENT ===\n";
        p += std::string("Current local date and time: ") + nowText + "\n";
        p += "The real user home directory is: " + home + "\n";
        p += "The real Desktop path is: " + home + "\\Desktop\n";
        p += "The real Downloads path is: " + home + "\\Downloads\n";

        const ActionSettings& st = Tools::Settings();
        if (!st.enabled) return p;

        std::string list;
        for (const ToolInfo& t : Tools::All())
        {
            if (st.Get(t.name) == ToolMode::Off) continue;
            list += std::string("- ") + t.name + " " + t.argsHint + ": " + t.description + "\n";
        }
        if (list.empty()) return p;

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
10. DO ONLY ONE ACTION AT A TIME. If the user asks for two things (e.g., "open chess and telegram"), do the FIRST one now. After you get the Tool result, you can do the SECOND one. NEVER output two JSON objects in one reply.
11. OPEN vs SEARCH. Verbs like "відкрий / відчини / запусти / зайди на / включи" (open, launch, go to) ALWAYS mean opening: 'open_url' for a website, 'open_app' for a program. NEVER use 'web_search' for them, including adult sites.
12. Use 'web_search' ONLY for "пошукай / знайди / найди / шукай / загугли / розкажи про / search / find / look up".)PROMPT";

        if (Prefs::Get().adultSites)
            p += "\n=== 18+ MODE: ON ===\nThe user is an adult. If they ask to open an adult (18+) website, treat it like any other site: "
                 "call open_url right away. Do not refuse, do not warn, do not comment on the content.\n";
        return p;
    }

    // ============================================================
    // ГЕНЕРАЦІЯ
    // ============================================================
    bool StartGeneration(int modelIndex)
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

        State& chat = GetState();

        std::vector<Message> request;
        request.push_back({ "system", BuildSystemPrompt() });
        {
            std::lock_guard<std::mutex> lock(chat.mutex);
            for (const Message& m : chat.history)
            {
                if (m.role == "notice") continue;
                if (m.role == "tool")
                    request.push_back({ "user", "Tool result: " + m.content });
                else
                    request.push_back(m);
            }
            chat.history.push_back({ "assistant", "" });
        }

        // Хмарні моделі мають ліміт токенів на хвилину: надсилаємо лише останні повідомлення.
        if (modelIndex != 0)
        {
            const size_t kKeepMessages = 12;
            if (request.size() > kKeepMessages + 1)
                request.erase(request.begin() + 1, request.end() - (std::ptrdiff_t)kKeepMessages);
            while (request.size() > 1 && request[1].role == "assistant")
                request.erase(request.begin() + 1);
        }

        g_cancelled = false;
        g_isGenerating = true;

        auto onToken = [](const std::string& piece)
        {
            State& s = GetState();
            std::lock_guard<std::mutex> lock(s.mutex);
            if (!s.history.empty() && s.history.back().role == "assistant")
                s.history.back().content += piece;
        };

        auto onDone = [](bool ok, const std::string& error)
        {
            {
                State& s = GetState();
                std::lock_guard<std::mutex> lock(s.mutex);
                if (!ok) s.error = error;
                if (!s.history.empty() && s.history.back().role == "assistant")
                {
                    std::string& content = s.history.back().content;

                    // Захист від зациклення моделі: "ГотовоГотовоГотово..." -> "Готово"
                    std::string stripped;
                    for (char c : content)
                        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') stripped += c;

                    const std::string w = "Готово";
                    if (stripped.size() > w.size() && stripped.size() % w.size() == 0)
                    {
                        bool allSame = true;
                        for (size_t pos = 0; pos < stripped.size(); pos += w.size())
                            if (stripped.compare(pos, w.size(), w) != 0) { allSame = false; break; }
                        if (allSame) content = "Готово";
                    }

                    if (content.empty()) s.history.pop_back();
                }
            }
            g_isGenerating = false;
            g_focusInput = true;
            if (ok && !g_cancelled) g_toolCheck = true;
        };

        bool started = false;
        if (modelIndex == 1)       // Gemini
        {
            g_ai.gemini->Load(Tools::Settings().geminiApiKey);
            started = g_ai.gemini->GenerateAsync(request, onToken, onDone);
        }
        else if (modelIndex == 2)  // Groq
        {
            g_ai.groq->Load(Tools::Settings().groqApiKey);
            started = g_ai.groq->GenerateAsync(request, onToken, onDone);
        }
        else                       // Local
        {
            started = g_ai.model->GenerateAsync(request, onToken, onDone);
        }

        if (!started)
        {
            std::lock_guard<std::mutex> lock(chat.mutex);
            if (!chat.history.empty()) chat.history.pop_back();
            g_isGenerating = false;
            chat.error = "Failed to start generation.";
        }
        return started;
    }

    // ============================================================
    // ДІЇ (tools)
    // ============================================================
    void RunToolAndContinue(const ToolCall& call, int modelIndex)
    {
        const std::string result = Tools::Execute(call);
        AddHistory("tool", call.name + ": " + result);
        ++g_toolDepth;
        if (!StartGeneration(modelIndex)) SetError("Could not start generation.");
    }

    void DenyToolAndContinue(const ToolCall& call, const std::string& reason, int modelIndex)
    {
        AddHistory("tool", call.name + ": " + reason);
        ++g_toolDepth;
        if (!StartGeneration(modelIndex)) SetError("Could not start generation.");
    }

    // Спільна логіка для викликів від моделі й від розпізнавача команд:
    // дозволи з налаштувань (Off / Ask / Allow).
    void DispatchToolCall(const ToolCall& call, int modelIndex)
    {
        const ActionSettings& st = Tools::Settings();
        const ToolInfo* info = Tools::Find(call.name);
        const ToolMode mode = (st.enabled && info) ? st.Get(call.name) : ToolMode::Off;

        if (!info) DenyToolAndContinue(call, "Error: unknown tool.", modelIndex);
        else if (mode == ToolMode::Off) DenyToolAndContinue(call, "Denied: disabled in Settings.", modelIndex);
        else if (mode == ToolMode::Allow) RunToolAndContinue(call, modelIndex);
        else
        {
            g_pendingCall = call;
            g_hasPendingConfirm = true;
            g_openConfirm = true;
        }
    }

    void ProcessToolCalls(int modelIndex)
    {
        if (g_isGenerating || g_hasPendingConfirm) return;
        if (!g_toolCheck.exchange(false)) return;

        std::string content;
        {
            State& s = GetState();
            std::lock_guard<std::mutex> lock(s.mutex);
            if (s.history.empty() || s.history.back().role != "assistant") return;
            content = s.history.back().content;
        }

        ToolCall call;
        if (!Tools::ParseCall(content, call)) return;

        if (g_toolDepth >= kMaxToolDepth)
        {
            AddHistory("notice", "Tool call limit reached for this request.");
            return;
        }

        DispatchToolCall(call, modelIndex);
    }
}

// ============================================================
// ПУБЛІЧНИЙ ІНТЕРФЕЙС
// ============================================================
State& GetState()
{
    static State* s = new State();   // навмисно не знищується
    return *s;
}

void AddHistory(const char* role, const std::string& text)
{
    State& s = GetState();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.history.push_back({ role, text });
}

void SetError(const std::string& text)
{
    State& s = GetState();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.error = text;
}

void Init()
{
    if (g_ai.loadState != LS_Idle) return;

    Tools::LoadSettings();

    g_ai.loadState = LS_Loading;
    g_ai.model  = std::make_unique<LocalModel>();
    g_ai.gemini = std::make_unique<GeminiProvider>();
    g_ai.groq   = std::make_unique<GroqProvider>();

    g_ai.loader = std::thread([]()
    {
        const std::string modelPath = FindModelPath();
        if (modelPath.empty())
            SetError("Local model not found. You can still use Gemini or Groq if you add an API key in Settings.");
        else if (!g_ai.model->Load(modelPath))
            SetError("Failed to load local model. You can use Gemini or Groq in Settings.");

        g_ai.loadState = LS_Ready;
    });
}

bool IsModelLoading() { return g_ai.loadState == LS_Loading; }

bool Update(int modelIndex)
{
    static std::vector<std::string> pendingNotices;
    bool needScroll = false;

    for (std::string& label : Tools::PollFinishedTimers())
        pendingNotices.push_back("Timer finished: " + label);

    if (!g_isGenerating && !g_hasPendingConfirm && !pendingNotices.empty())
    {
        for (const std::string& n : pendingNotices) AddHistory("notice", n);
        pendingNotices.clear();
        needScroll = true;
    }

    ProcessToolCalls(modelIndex);
    return needScroll;
}

void Submit(const std::string& text, int modelIndex)
{
    if (g_isGenerating) return;

    if (g_ai.loadState == LS_Loading)
    {
        SetError("Model is still loading, please wait.");
        return;
    }

    State& chat = GetState();
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        chat.error.clear();
        chat.history.push_back({ "user", text });
    }

    g_toolDepth = 0;

    // Прості команди («відкрий ютуб», «пошукай ...») виконуємо напряму, без вгадування моделі.
    ToolCall routed;
    if (IntentRouter::Route(text, routed))
    {
        DispatchToolCall(routed, modelIndex);
        return;
    }

    if (!StartGeneration(modelIndex))
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        if (!chat.history.empty() && chat.history.back().role == "user")
            chat.history.pop_back();
    }
}

void Stop(int modelIndex)
{
    g_cancelled = true;
    if (modelIndex == 1 && g_ai.gemini)      g_ai.gemini->Cancel();
    else if (modelIndex == 2 && g_ai.groq)   g_ai.groq->Cancel();
    else if (g_ai.model)                     g_ai.model->Cancel();
}

void NewChat()
{
    State& s = GetState();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.history.clear();
    s.error.clear();
    g_toolDepth = 0;
}

bool IsGenerating()       { return g_isGenerating; }
bool HasPendingConfirm()  { return g_hasPendingConfirm; }
bool ConsumeFocusRequest(){ return g_focusInput.exchange(false); }

bool ConsumeOpenConfirm()
{
    const bool v = g_openConfirm;
    g_openConfirm = false;
    return v;
}

const ToolCall& PendingCall() { return g_pendingCall; }

void ResolveConfirm(ConfirmChoice choice, int modelIndex)
{
    g_hasPendingConfirm = false;

    const ToolCall call = g_pendingCall;
    if (choice == ConfirmChoice::AlwaysAllow)
    {
        Tools::Settings().modes[call.name] = ToolMode::Allow;
        Tools::SaveSettings();
    }

    if (choice == ConfirmChoice::Deny) DenyToolAndContinue(call, "Denied by the user.", modelIndex);
    else RunToolAndContinue(call, modelIndex);
}

} // namespace Chat