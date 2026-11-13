#include "luma_ui.h"
#include "imgui.h"
#include "../ai/local_model.h"
#include "../ai/tools.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// ============================================================
// ГЛОБАЛЬНИЙ СТАН
// (порядок оголошення важливий: g_ai знищується першим і зупиняє потоки,
//  які ще можуть звертатися до g_chat)
// ============================================================
static const char* kSystemPrompt =
    "Ти Luma — особистий десктопний асистент. "
    "Відповідай українською мовою, коротко і по суті.";

static const char* kModelFile = "Qwen3-4B-Q4_K_M.gguf";
static const int   kMaxToolDepth = 3;   // скільки дій поспіль може виконати модель за один запит

// Ролі в історії:
//   "user", "assistant" — звичайні;
//   "tool"   — результат дії (модель бачить його як "Tool result: ...");
//   "notice" — службове повідомлення тільки для UI (наприклад, таймер).
struct ChatState
{
    std::mutex           mutex;
    std::vector<Message> history;
    std::string          error;
};
static ChatState g_chat;

static std::atomic<bool> g_isGenerating(false);
static std::atomic<bool> g_focusInput(false);
static std::atomic<bool> g_toolCheck(false);   // після генерації треба перевірити, чи це виклик дії
static std::atomic<bool> g_cancelled(false);

// Стан обробки дій (тільки UI-потік)
static int      g_toolDepth = 0;
static bool     g_hasPendingConfirm = false;
static bool     g_openConfirm = false;
static ToolCall g_pendingCall;

enum LoadState { LS_Idle = 0, LS_Loading = 1, LS_Ready = 2, LS_Failed = 3 };

struct AIState
{
    std::unique_ptr<LocalModel> model;
    std::thread                 loader;
    std::atomic<int>            loadState{ LS_Idle };

    ~AIState()
    {
        if (model) model->Cancel();
        if (loader.joinable()) loader.join();
        model.reset();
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

// Шукає models/<файл> у поточній папці і в усіх батьківських (до 6 рівнів).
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

// Модель вантажиться в окремому потоці, щоб вікно не зависало на старті.
void InitLumaAI()
{
    if (g_ai.loadState != LS_Idle) return;

    Tools::LoadSettings();

    g_ai.loadState = LS_Loading;
    g_ai.model = std::make_unique<LocalModel>();

    g_ai.loader = std::thread([]()
    {
        const std::string modelPath = FindModelPath();
        if (modelPath.empty())
        {
            SetError(std::string("Model file not found. Put it at <project>/models/") + kModelFile +
                     " (searched from: " + std::filesystem::current_path().string() + " upwards).");
            g_ai.loadState = LS_Failed;
            return;
        }

        if (!g_ai.model->Load(modelPath))
        {
            SetError("Failed to load model. Check if the file is valid GGUF format.");
            g_ai.loadState = LS_Failed;
            return;
        }

        g_ai.loadState = LS_Ready;
    });
}

// ============================================================
// СТИЛЬ LUMA
// ============================================================
void ApplyLumaStyle()
{
    // Кириличний шрифт, інакше українські літери виглядають як ???
    ImGuiIO& io = ImGui::GetIO();
    const char* fontPath = "C:\\Windows\\Fonts\\segoeui.ttf";
    if (std::filesystem::exists(fontPath))
    {
        ImFont* font = io.Fonts->AddFontFromFileTTF(fontPath, 18.0f, nullptr,
                                                    io.Fonts->GetGlyphRangesCyrillic());
        if (font) io.FontDefault = font;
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
    if (disabled)
        ImGui::TextDisabled("%s", text);
    else
        ImGui::TextUnformatted(text);
}

static void WrappedText(const std::string& text)
{
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
}

// ============================================================
// ГЕНЕРАЦІЯ
// ============================================================

// System prompt = характер Luma + список дозволених дій (тільки ті, що не Off).
static std::string BuildSystemPrompt()
{
    std::string p = kSystemPrompt;

    const ActionSettings& st = Tools::Settings();
    if (!st.enabled) return p;

    std::string list;
    for (const ToolInfo& t : Tools::All())
    {
        if (st.Get(t.name) == ToolMode::Off) continue;
        list += std::string("- ") + t.name + " " + t.argsHint + ": " + t.description + "\n";
    }
    if (list.empty()) return p;

    p += "\n\nYou can control the user's computer with tools:\n" + list + R"(
To use a tool, reply with ONLY one JSON object and nothing else, for example:
{"tool":"open_url","args":{"url":"https://youtube.com"}}
Use a tool only when the user clearly asks for an action. All argument values must be strings.
After a message starting with "Tool result:" arrives, briefly tell the user the outcome in Ukrainian.
For normal questions, answer normally without JSON.)";

    return p;
}

// Запускає генерацію відповіді за поточною історією.
static bool StartGeneration()
{
    if (!g_ai.model || g_ai.loadState != LS_Ready) return false;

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
        g_chat.history.push_back({ "assistant", "" });   // сюди стрімляться токени
    }

    g_cancelled = false;
    g_isGenerating = true;

    const bool started = g_ai.model->GenerateAsync(
        request,
        [](const std::string& piece)
        {
            std::lock_guard<std::mutex> lock(g_chat.mutex);
            g_chat.history.back().content += piece;
        },
        [](bool ok, const std::string& error)
        {
            {
                std::lock_guard<std::mutex> lock(g_chat.mutex);
                if (!ok) g_chat.error = error;
                if (!g_chat.history.empty() &&
                    g_chat.history.back().role == "assistant" &&
                    g_chat.history.back().content.empty())
                {
                    g_chat.history.pop_back();
                }
            }
            g_isGenerating = false;
            g_focusInput = true;
            if (ok && !g_cancelled) g_toolCheck = true;
        });

    if (!started)
    {
        std::lock_guard<std::mutex> lock(g_chat.mutex);
        g_chat.history.pop_back();
        g_isGenerating = false;
    }
    return started;
}

static void SubmitPrompt(const std::string& text, int modelIndex)
{
    if (modelIndex != 0)
    {
        SetError("Gemini backend is not connected yet.");
        return;
    }
    if (g_ai.loadState == LS_Loading)
    {
        SetError("Model is still loading, please wait.");
        return;
    }
    if (g_ai.loadState != LS_Ready)
    {
        return; // причина вже показана в g_chat.error
    }

    {
        std::lock_guard<std::mutex> lock(g_chat.mutex);
        g_chat.error.clear();
        g_chat.history.push_back({ "user", text });
    }

    g_toolDepth = 0;
    if (!StartGeneration())
    {
        std::lock_guard<std::mutex> lock(g_chat.mutex);
        g_chat.history.pop_back(); // user
        g_chat.error = "Could not start generation.";
    }
}

// ============================================================
// ДІЇ (tools)
// ============================================================

// Виконує дію, додає результат в історію і просить модель відповісти.
static void RunToolAndContinue(const ToolCall& call)
{
    const std::string result = Tools::Execute(call);
    AddHistory("tool", call.name + ": " + result);
    ++g_toolDepth;
    if (!StartGeneration())
        SetError("Could not start generation.");
}

static void DenyToolAndContinue(const ToolCall& call, const std::string& reason)
{
    AddHistory("tool", call.name + ": " + reason);
    ++g_toolDepth;
    if (!StartGeneration())
        SetError("Could not start generation.");
}

// Викликається щокадру з UI-потоку: дивиться, чи остання відповідь моделі — виклик дії.
static void ProcessToolCalls()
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
    if (!Tools::ParseCall(content, call)) return;

    if (g_toolDepth >= kMaxToolDepth)
    {
        AddHistory("notice", "Tool call limit reached for this request.");
        return;
    }

    const ActionSettings& st = Tools::Settings();
    const ToolInfo* info = Tools::Find(call.name);
    const ToolMode mode = (st.enabled && info) ? st.Get(call.name) : ToolMode::Off;

    if (!info)
    {
        DenyToolAndContinue(call, "Error: unknown tool.");
    }
    else if (mode == ToolMode::Off)
    {
        DenyToolAndContinue(call, "Denied: this action is disabled in Settings.");
    }
    else if (mode == ToolMode::Allow)
    {
        RunToolAndContinue(call);
    }
    else // Ask
    {
        g_pendingCall = call;
        g_hasPendingConfirm = true;
        g_openConfirm = true;
    }
}

// ============================================================
// ВІКНА: НАЛАШТУВАННЯ І ПІДТВЕРДЖЕННЯ
// ============================================================
static void DrawSettingsModal(float windowHeight)
{
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(560.0f, 0.0f), ImVec2(560.0f, std::max(200.0f, windowHeight - 40.0f)));

    if (!ImGui::BeginPopupModal("Settings", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;

    ActionSettings& st = Tools::Settings();
    bool changed = false;

    ImGui::TextUnformatted("Actions");
    ImGui::Separator();

    changed |= ImGui::Checkbox("Allow Luma to perform actions", &st.enabled);
    ImGui::TextDisabled("Off - never.  Ask - confirm every time.  Allow - run without asking.");
    ImGui::Spacing();

    if (!st.enabled) ImGui::BeginDisabled();

    // Швидке масове перемикання режиму для всіх дій.
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Set all to:");
    const char* bulkLabels[] = { "Off", "Ask", "Allow" };
    for (int m = 0; m < 3; ++m)
    {
        ImGui::SameLine();
        if (ImGui::Button(bulkLabels[m], ImVec2(70.0f, 0.0f)))
        {
            for (const ToolInfo& t : Tools::All())
                st.modes[t.name] = (ToolMode)m;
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
    ImGui::TextDisabled("Coming soon");

    ImGui::Spacing();
    ImGui::TextDisabled("Data folder:");
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tools::DataDir().c_str());
    ImGui::PopTextWrapPos();

    ImGui::Spacing();
    if (ImGui::Button("Close", ImVec2(90.0f, 0.0f)))
        ImGui::CloseCurrentPopup();

    ImGui::EndPopup();
}

static void DrawConfirmModal()
{
    if (g_openConfirm)
    {
        ImGui::OpenPopup("Confirm action");
        g_openConfirm = false;
    }

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(420.0f, 0.0f), ImVec2(420.0f, FLT_MAX));

    if (!ImGui::BeginPopupModal("Confirm action", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;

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
        if (choice == AlwaysAllow)
        {
            Tools::Settings().modes[call.name] = ToolMode::Allow;
            Tools::SaveSettings();
        }

        if (choice == Deny)
            DenyToolAndContinue(call, "Denied by the user.");
        else
            RunToolAndContinue(call);
    }

    ImGui::EndPopup();
}

// ============================================================
// ІНТЕРФЕЙС
// ============================================================
void DrawLuma()
{
    InitLumaAI();

    static char prompt[1024] = {};
    static int modelIndex = 0;
    static bool scrollToBottom = false;
    static std::vector<std::string> pendingNotices;

    // Таймери: повідомлення додаємо в чат лише коли йде не генерація,
    // щоб не зіпсувати рядок, у який зараз стрімляться токени.
    for (std::string& label : Tools::PollFinishedTimers())
        pendingNotices.push_back("Timer finished: " + label);
    if (!g_isGenerating && !g_hasPendingConfirm && !pendingNotices.empty())
    {
        for (const std::string& n : pendingNotices) AddHistory("notice", n);
        pendingNotices.clear();
        scrollToBottom = true;
    }

    ProcessToolCalls();

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;

    ImGui::Begin("LumaRoot", nullptr, flags);
    const float windowWidth = ImGui::GetWindowWidth();
    const float windowHeight = ImGui::GetWindowHeight();
    const bool generating = g_isGenerating;
    const bool busy = generating || g_hasPendingConfirm;

    // --------------------------------------------------------
    // ВЕРХНЯ ПАНЕЛЬ: New chat / назва / Settings
    // --------------------------------------------------------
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

    DrawSettingsModal(windowHeight);
    DrawConfirmModal();

    CenterText("L U M A", 18.0f);
    if (g_ai.loadState == LS_Loading)
        CenterText("Loading model...", 42.0f, true);
    else
        CenterText("Your desktop assistant", 42.0f, true);

    // --------------------------------------------------------
    // ЧАТ
    // --------------------------------------------------------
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
            const Message& m = g_chat.history[i];

            if (m.role == "tool" || m.role == "notice")
            {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled("> %s", m.content.c_str());
                ImGui::PopTextWrapPos();
                ImGui::Spacing();
                continue;
            }

            const bool isUser = (m.role == "user");
            if (isUser)
                ImGui::TextDisabled("You");
            else
                ImGui::TextColored(accent, "Luma");

            if (!isUser && m.content.empty() && generating)
            {
                ImGui::TextDisabled("thinking...");
            }
            else
            {
                // Відповідь-виклик дії (JSON) показуємо приглушено.
                const size_t first = m.content.find_first_not_of(" \t\r\n");
                const bool looksLikeCall = !isUser && first != std::string::npos &&
                    (m.content[first] == '{' || m.content.compare(first, 3, "```") == 0);

                if (looksLikeCall) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
                WrappedText(m.content);
                if (looksLikeCall) ImGui::PopStyleColor();
            }

            ImGui::Spacing();
            ImGui::Spacing();
        }

        if (!g_chat.error.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.45f, 0.45f, 1.0f));
            WrappedText(g_chat.error);
            ImGui::PopStyleColor();
        }
    }

    // Автопрокрутка: після відправки і поки користувач не відкрутив вгору.
    const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 40.0f;
    if (scrollToBottom)
    {
        ImGui::SetScrollHereY(1.0f);
        scrollToBottom = false;
    }
    else if (busy && atBottom)
    {
        ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();

    // --------------------------------------------------------
    // РЯДОК ВВОДУ: поле / вибір моделі / Send або Stop
    // --------------------------------------------------------
    const float gap = 8.0f;
    const float modelWidth = 145.0f;
    const float sendWidth = 64.0f;
    const float promptWidth = std::max(80.0f, areaWidth - modelWidth - sendWidth - 2.0f * gap);

    ImGui::SetCursorPos(ImVec2(areaX, inputY));
    ImGui::SetNextItemWidth(promptWidth);

    if (busy) ImGui::BeginDisabled();
    if (g_focusInput.exchange(false))
        ImGui::SetKeyboardFocusHere();
    const bool enter = ImGui::InputTextWithHint(
        "##LumaPrompt", "Ask Luma anything...", prompt, sizeof(prompt),
        ImGuiInputTextFlags_EnterReturnsTrue);

    ImGui::SameLine(0.0f, gap);
    ImGui::SetNextItemWidth(modelWidth);
    const char* modelNames[] = { "Local (Qwen3)", "Gemini (Soon)" };
    ImGui::Combo("##Model", &modelIndex, modelNames, IM_ARRAYSIZE(modelNames));
    ImGui::SameLine(0.0f, gap);
    if (busy) ImGui::EndDisabled();

    if (generating)
    {
        if (ImGui::Button("Stop", ImVec2(sendWidth, 0.0f)) && g_ai.model)
        {
            g_cancelled = true;
            g_ai.model->Cancel();
        }
    }
    else
    {
        if (g_hasPendingConfirm) ImGui::BeginDisabled();
        const bool sendPressed = ImGui::Button("Send", ImVec2(sendWidth, 0.0f));
        if (g_hasPendingConfirm) ImGui::EndDisabled();

        if ((sendPressed || enter) && prompt[0] != '\0' && !g_hasPendingConfirm)
        {
            const std::string text = prompt;
            prompt[0] = '\0';
            scrollToBottom = true;
            SubmitPrompt(text, modelIndex);
        }
    }

    ImGui::End();
}