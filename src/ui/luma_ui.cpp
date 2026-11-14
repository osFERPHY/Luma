// Лише інтерфейс (ImGui). Уся логіка живе в інших модулях:
//   ai/chat_controller  — чат, генерація, інструменти
//   voice/voice_control — wake-слово, мікрофон, Whisper
//   core/prefs          — збереження налаштувань

#include "util/text_utils.h"   // тягне windows.h (GetFileAttributesA)

#include "ui/luma_ui.h"
#include "imgui.h"
#include "chat/chat_controller.h"
#include "tools/tools.h"
#include "settings/prefs.h"
#include "voice/voice_control.h"
#include "voice/voice_input.h"

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

// ============================================================
// СТИЛЬ LUMA
// ============================================================
void ApplyLumaStyle()
{
    ImGuiIO& io = ImGui::GetIO();

    static const ImWchar customRanges[] = {
        0x0020, 0x00FF, // Basic Latin + Latin Supplement
        0x0370, 0x03FF, // Greek
        0x0400, 0x052F, // Cyrillic + Supplement (і ї є ґ)
        0x2000, 0x206F, // General Punctuation
        0x2190, 0x21FF, // Arrows
        0x2500, 0x257F, // Box Drawing
        0x25A0, 0x25FF, // Geometric Shapes
        0x2600, 0x27BF, // Символи
        0xFF00, 0xFFEF, // Fullwidth forms
        0,
    };

    const char* fontPath      = "C:\\Windows\\Fonts\\segoeui.ttf";
    const char* emojiFontPath = "C:\\Windows\\Fonts\\seguisym.ttf";

    if (GetFileAttributesA(fontPath) != INVALID_FILE_ATTRIBUTES)
    {
        ImFont* font = io.Fonts->AddFontFromFileTTF(fontPath, 18.0f, nullptr, customRanges);
        if (font) io.FontDefault = font;

        if (GetFileAttributesA(emojiFontPath) != INVALID_FILE_ATTRIBUTES)
        {
            ImFontConfig cfg;
            cfg.MergeMode = true;
            cfg.PixelSnapH = true;
            io.Fonts->AddFontFromFileTTF(emojiFontPath, 18.0f, &cfg, customRanges);
        }
    }

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();

    style.WindowRounding    = 0.0f;
    style.ChildRounding     = 8.0f;
    style.FrameRounding     = 8.0f;
    style.PopupRounding     = 10.0f;
    style.GrabRounding      = 8.0f;
    style.WindowPadding     = ImVec2(20.0f, 20.0f);
    style.FramePadding      = ImVec2(13.0f, 10.0f);
    style.ItemSpacing       = ImVec2(8.0f, 8.0f);
    style.WindowBorderSize  = 0.0f;
    style.PopupBorderSize   = 1.0f;
    style.FrameBorderSize   = 1.0f;
    style.ScrollbarRounding = 8.0f;

    ImVec4* c = style.Colors;
    c[ImGuiCol_WindowBg]       = ImVec4(0.055f, 0.055f, 0.070f, 1.0f);
    c[ImGuiCol_PopupBg]        = ImVec4(0.095f, 0.095f, 0.12f, 1.0f);
    c[ImGuiCol_Border]         = ImVec4(0.20f, 0.20f, 0.26f, 1.0f);
    c[ImGuiCol_Text]           = ImVec4(0.93f, 0.93f, 0.96f, 1.0f);
    c[ImGuiCol_TextDisabled]   = ImVec4(0.49f, 0.49f, 0.57f, 1.0f);
    c[ImGuiCol_FrameBg]        = ImVec4(0.10f, 0.10f, 0.13f, 1.0f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.14f, 0.14f, 0.18f, 1.0f);
    c[ImGuiCol_FrameBgActive]  = ImVec4(0.15f, 0.15f, 0.20f, 1.0f);
    c[ImGuiCol_Button]         = ImVec4(0.13f, 0.13f, 0.17f, 1.0f);
    c[ImGuiCol_ButtonHovered]  = ImVec4(0.19f, 0.18f, 0.26f, 1.0f);
    c[ImGuiCol_ButtonActive]   = ImVec4(0.25f, 0.22f, 0.35f, 1.0f);
    c[ImGuiCol_Header]         = ImVec4(0.19f, 0.18f, 0.25f, 1.0f);
    c[ImGuiCol_HeaderHovered]  = ImVec4(0.25f, 0.22f, 0.34f, 1.0f);
    c[ImGuiCol_HeaderActive]   = ImVec4(0.30f, 0.26f, 0.40f, 1.0f);
    c[ImGuiCol_CheckMark]      = ImVec4(0.70f, 0.60f, 0.95f, 1.0f);
}

// ============================================================
// ДОПОМІЖНІ UI-ФУНКЦІЇ
// ============================================================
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

// InputTextMultiline has no built-in soft wrap. Insert visual line breaks at
// UTF-8 character boundaries so the read-only widget stays selectable.
// The separate Copy button copies the original text without visual breaks.
static void SelectableWrappedText(const std::string& text, bool disabled)
{
    if (text.empty()) return;
    const float width = std::max(30.0f, ImGui::GetContentRegionAvail().x);
    const float wrapWidth = std::max(12.0f, width - ImGui::GetStyle().ScrollbarSize - 8.0f);
    std::string wrapped;
    wrapped.reserve(text.size() + text.size() / 32 + 1);
    float lineWidth = 0.0f;
    size_t lines = 1;
    for (size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\n') { wrapped += '\n'; ++lines; lineWidth = 0.0f; ++i; continue; }
        if (c == '\r') { ++i; continue; }
        size_t bytes = c < 0x80 ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : ((c & 0xF8) == 0xF0 ? 4 : 1)));
        bytes = std::min(bytes, text.size() - i);
        const char* first = text.data() + i;
        const float glyphWidth = ImGui::CalcTextSize(first, first + bytes, false).x;
        if (lineWidth > 0.0f && lineWidth + glyphWidth > wrapWidth) {
            wrapped += '\n'; ++lines; lineWidth = 0.0f;
        }
        wrapped.append(first, bytes);
        lineWidth += glyphWidth;
        i += bytes;
    }
    std::vector<char> buffer(wrapped.begin(), wrapped.end());
    buffer.push_back('\0');
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    if (disabled) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    const float height = std::max(ImGui::GetTextLineHeight() + 4.0f, lines * ImGui::GetTextLineHeight() + 4.0f);
    ImGui::InputTextMultiline("##selectable", buffer.data(), buffer.size(), ImVec2(width, height), ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_NoHorizontalScroll);
    if (disabled) ImGui::PopStyleColor();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

// ============================================================
// НАЛАШТУВАННЯ: ГОЛОС
// ============================================================
static std::vector<std::string> g_micDevices;   // оновлюється при відкритті вікна налаштувань

static void DrawWhisperModelPicker()
{
    Prefs::Data& pr = Prefs::Get();

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Whisper model");
    ImGui::SameLine(190.0f);

    const std::string preview = (pr.whisperChoice == "auto") ? "Auto (best available)" : pr.whisperChoice;
    ImGui::SetNextItemWidth(260.0f);
    if (ImGui::BeginCombo("##whispermodel", preview.c_str()))
    {
        if (ImGui::Selectable("Auto (best available)", pr.whisperChoice == "auto"))
        {
            pr.whisperChoice = "auto";
            Prefs::SaveWhisper();
            VoiceCtl::ApplyWhisperChoice(true);
        }
        for (const VoiceCtl::WhisperModelInfo& m : VoiceCtl::WhisperModels())
        {
            char label[256];
            sprintf_s(label, "%s  (%.0f MB)", m.name.c_str(), m.sizeMb);
            if (ImGui::Selectable(label, pr.whisperChoice == m.name))
            {
                pr.whisperChoice = m.name;
                Prefs::SaveWhisper();
                VoiceCtl::ApplyWhisperChoice(true);
            }
        }
        ImGui::EndCombo();
    }

    if (VoiceCtl::WhisperModels().empty())
        ImGui::TextDisabled("No models found. Put ggml-*.bin files into the 'models' folder.");
    else
        ImGui::TextDisabled("Active: %s", VoiceCtl::ActiveWhisper().empty() ? "-" : VoiceCtl::ActiveWhisper().c_str());
}

static void DrawMicSettings()
{
    Prefs::Data& pr = Prefs::Get();

    // --- Пристрій ---
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Microphone");
    ImGui::SameLine(190.0f);

    const std::string preview = pr.micDevice.empty() ? "System default" : pr.micDevice;
    ImGui::SetNextItemWidth(260.0f);
    if (ImGui::BeginCombo("##micdevice", preview.c_str()))
    {
        if (ImGui::Selectable("System default", pr.micDevice.empty()))
        {
            pr.micDevice.clear();
            Prefs::SaveMic();
            VoiceCtl::ApplyMicSettings();
        }
        for (size_t i = 0; i < g_micDevices.size(); ++i)
        {
            ImGui::PushID((int)i);
            if (ImGui::Selectable(g_micDevices[i].c_str(), pr.micDevice == g_micDevices[i]))
            {
                pr.micDevice = g_micDevices[i];
                Prefs::SaveMic();
                VoiceCtl::ApplyMicSettings();
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }

    // --- Чутливість ---
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Sensitivity");
    ImGui::SameLine(190.0f);
    ImGui::SetNextItemWidth(260.0f);
    if (ImGui::SliderInt("##micsens", &pr.micSensitivity, 0, 100, "%d%%")) VoiceCtl::ApplyMicSettings();
    if (ImGui::IsItemDeactivatedAfterEdit()) Prefs::SaveMic();

    // --- Рівень мікрофона (працює, поки йде прослуховування) ---
    const bool listening = VoiceInput::Get().IsListening();
    const double vol = listening ? (double)VoiceInput::Get().GetMicVolume() : 0.0;
    const double thr = (double)VoiceInput::Get().GetSpeechThreshold();

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Mic level");
    ImGui::SameLine(190.0f);

    const float barW = 260.0f, barH = 18.0f;
    const float pad  = std::max(0.0f, (ImGui::GetFrameHeight() - barH) * 0.5f);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + pad);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    dl->AddRectFilled(p, ImVec2(p.x + barW, p.y + barH), IM_COL32(40, 40, 52, 255), 4.0f);
    const float lvl = VoiceCtl::LevelPos(vol);
    if (lvl > 0.0f)
        dl->AddRectFilled(p, ImVec2(p.x + barW * lvl, p.y + barH),
                          vol > thr ? IM_COL32(240, 115, 115, 255) : IM_COL32(150, 130, 230, 255), 4.0f);
    const float tx = p.x + barW * VoiceCtl::LevelPos(thr);
    dl->AddLine(ImVec2(tx, p.y - 2.0f), ImVec2(tx, p.y + barH + 2.0f), IM_COL32(255, 255, 255, 230), 2.0f);
    ImGui::Dummy(ImVec2(barW, barH + pad));

    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled(listening
        ? "Speak: the bar should cross the white line. If background noise crosses it, lower the sensitivity."
        : "Press Num 7 to start listening and see the level here.");
    ImGui::PopTextWrapPos();
}

// ============================================================
// ВІКНА: НАЛАШТУВАННЯ І ПІДТВЕРДЖЕННЯ
// ============================================================
static void DrawSettingsModal(float windowHeight)
{
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(560.0f, 0.0f), ImVec2(560.0f, std::max(200.0f, windowHeight - 40.0f)));

    if (!ImGui::BeginPopupModal("Settings", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;

    ActionSettings& st = Tools::Settings();
    Prefs::Data& pr = Prefs::Get();
    bool changed = false;

    static char geminiKey[256] = "";
    static char groqKey[256]   = "";

    // Підтягуємо збережені значення щоразу, коли вікно відкривається.
    if (ImGui::IsWindowAppearing())
    {
        strncpy_s(geminiKey, st.geminiApiKey.c_str(), _TRUNCATE);
        strncpy_s(groqKey,   st.groqApiKey.c_str(),   _TRUNCATE);
        VoiceCtl::ScanWhisperModels();
        g_micDevices = VoiceInput::ListInputDevices();
    }

    // --- Ключі (зберігаються автоматично, коли поле втрачає фокус) ---
    ImGui::TextUnformatted("API keys");
    ImGui::Separator();

    static bool showKeys = false;
    const ImGuiInputTextFlags keyFlags = showKeys ? 0 : ImGuiInputTextFlags_Password;

    // Підпис завжди видно (підказка всередині поля зникає, щойно там є текст).
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Gemini");
    ImGui::SameLine(110.0f);
    ImGui::SetNextItemWidth(410.0f);
    ImGui::InputTextWithHint("##gemini_key", "paste key here", geminiKey, sizeof(geminiKey), keyFlags);
    if (ImGui::IsItemDeactivatedAfterEdit()) { st.geminiApiKey = geminiKey; changed = true; }
    ImGui::SetCursorPosX(110.0f);
    ImGui::TextDisabled("%s  |  aistudio.google.com/app/apikey", geminiKey[0] ? "set" : "not set");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Groq");
    ImGui::SameLine(110.0f);
    ImGui::SetNextItemWidth(410.0f);
    ImGui::InputTextWithHint("##groq_key", "paste key here", groqKey, sizeof(groqKey), keyFlags);
    if (ImGui::IsItemDeactivatedAfterEdit()) { st.groqApiKey = groqKey; changed = true; }
    ImGui::SetCursorPosX(110.0f);
    ImGui::TextDisabled("%s  |  console.groq.com/keys", groqKey[0] ? "set" : "not set");

    ImGui::Checkbox("Show keys", &showKeys);

    ImGui::Spacing();

    // --- Загальне ---
    ImGui::TextUnformatted("General");
    ImGui::Separator();

    changed |= ImGui::Checkbox("Allow Luma to perform actions", &st.enabled);
    if (ImGui::Checkbox("18+ mode: open adult sites without warnings", &pr.adultSites)) Prefs::SaveUi();

    ImGui::Spacing();

    // --- Інструменти ---
    ImGui::TextUnformatted("Tools");
    ImGui::Separator();
    ImGui::TextDisabled("Off - never.  Ask - confirm every time.  Allow - run without asking.");
    ImGui::TextWrapped("Apply one mode to every tool:");
    if (!st.enabled) ImGui::BeginDisabled();
    if (ImGui::Button("Off all")) {
        for (const ToolInfo& t : Tools::All()) st.modes[t.name] = ToolMode::Off;
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Ask all")) {
        for (const ToolInfo& t : Tools::All()) st.modes[t.name] = ToolMode::Ask;
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Allow all")) {
        for (const ToolInfo& t : Tools::All()) st.modes[t.name] = ToolMode::Allow;
        changed = true;
    }
    ImGui::TextWrapped("Warning: Allow all also permits commands, file deletion and screen uploads without confirmation.");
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
        ImGui::PopID();
    }
    if (!st.enabled) ImGui::EndDisabled();

    if (changed) Tools::SaveSettings();

    ImGui::Spacing();

    // --- Голосове керування ---
    ImGui::TextUnformatted("Voice input");
    ImGui::Separator();
    ImGui::TextDisabled("Num 7 - start listening, Num 8 - stop. Say \"Лума, ...\" to give a command.");
    DrawMicSettings();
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
    if (Chat::ConsumeOpenConfirm()) ImGui::OpenPopup("Confirm action");

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(420.0f, 0.0f), ImVec2(420.0f, FLT_MAX));

    if (!ImGui::BeginPopupModal("Confirm action", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;

    ImGui::TextUnformatted("Luma wants to run an action:");
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.70f, 0.60f, 0.95f, 1.0f));
    WrappedText(Tools::Describe(Chat::PendingCall()));
    ImGui::PopStyleColor();
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    bool picked = false;
    Chat::ConfirmChoice choice = Chat::ConfirmChoice::Deny;
    if (ImGui::Button("Allow once", ImVec2(110.0f, 0.0f)))   { picked = true; choice = Chat::ConfirmChoice::AllowOnce; }
    ImGui::SameLine();
    if (ImGui::Button("Always allow", ImVec2(120.0f, 0.0f))) { picked = true; choice = Chat::ConfirmChoice::AlwaysAllow; }
    ImGui::SameLine();
    if (ImGui::Button("Deny", ImVec2(80.0f, 0.0f)))          { picked = true; choice = Chat::ConfirmChoice::Deny; }

    if (picked)
    {
        ImGui::CloseCurrentPopup();
        Chat::ResolveConfirm(choice, modelIndex);
    }

    ImGui::EndPopup();
}

// ============================================================
// ГОЛОВНЕ ВІКНО
// ============================================================
void DrawLuma()
{
    Chat::Init();
    Prefs::LoadAll();
    VoiceCtl::Init();
    VoiceCtl::Update();

    static char prompt[1024] = {};
    static int  modelIndex = 2;
    static bool scrollToBottom = false;

    if (Chat::Update(modelIndex)) scrollToBottom = true;

    // Голосові команди виконуємо тут, у UI-потоці.
    if (!Chat::IsGenerating() && !Chat::HasPendingConfirm())
    {
        std::string voiceCmd;
        if (VoiceCtl::PopCommand(voiceCmd))
        {
            Chat::Submit(voiceCmd, modelIndex);
            scrollToBottom = true;
        }
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;

    ImGui::Begin("LumaRoot", nullptr, flags);
    const float windowWidth  = ImGui::GetWindowWidth();
    const float windowHeight = ImGui::GetWindowHeight();
    const bool generating = Chat::IsGenerating();
    const bool busy = generating || Chat::HasPendingConfirm();

    // --- Верхні кнопки ---
    const float topButtonWidth = 96.0f;
    ImGui::SetCursorPos(ImVec2(20.0f, 20.0f));
    if (busy) ImGui::BeginDisabled();
    if (ImGui::Button("New chat", ImVec2(topButtonWidth, 0.0f)))
        Chat::NewChat();
    if (busy) ImGui::EndDisabled();

    ImGui::SetCursorPos(ImVec2(std::max(20.0f, windowWidth - topButtonWidth - 20.0f), 20.0f));
    if (ImGui::Button("Settings", ImVec2(topButtonWidth, 0.0f)))
        ImGui::OpenPopup("Settings");

    DrawSettingsModal(windowHeight);
    DrawConfirmModal(modelIndex);

    // --- Заголовок і статус ---
    CenterText("L U M A", 18.0f);

    if (Chat::IsModelLoading())
    {
        CenterText("Loading model...", 42.0f, true);
    }
    else if (VoiceInput::Get().IsProcessing())
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.75f, 0.45f, 1.0f));
        CenterText("Whisper обробляє текст...", 42.0f, false);
        ImGui::PopStyleColor();
    }
    else if (VoiceInput::Get().IsListening())
    {
        const int vol = VoiceInput::Get().GetMicVolume();
        char buf[64];
        if (vol > VoiceInput::Get().GetSpeechThreshold())
        {
            sprintf_s(buf, "● Записую...");
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.45f, 0.45f, 1.0f));
        }
        else
        {
            sprintf_s(buf, "● Слухаю...");
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.49f, 0.49f, 0.57f, 1.0f));
        }
        CenterText(buf, 42.0f, false);
        ImGui::PopStyleColor();
    }
    else
    {
        CenterText("Your desktop assistant", 42.0f, true);
    }

    // --- Чат ---
    const float areaWidth   = std::min(700.0f, std::max(300.0f, windowWidth - 60.0f));
    const float areaX       = std::max(20.0f, (windowWidth - areaWidth) * 0.5f);
    const float chatTop     = 80.0f;
    const float inputHeight = ImGui::GetFrameHeight();
    const float inputY      = windowHeight - 20.0f - inputHeight;
    const float chatHeight  = std::max(100.0f, inputY - chatTop - 12.0f);

    ImGui::SetCursorPos(ImVec2(areaX, chatTop));
    ImGui::BeginChild("Chat", ImVec2(areaWidth, chatHeight), true);
    {
        Chat::State& chat = Chat::GetState();
        std::lock_guard<std::mutex> lock(chat.mutex);

        if (chat.history.empty() && chat.error.empty())
            ImGui::TextDisabled("Say hi to Luma.");

        const ImVec4 accent(0.70f, 0.60f, 0.95f, 1.0f);
        for (size_t i = 0; i < chat.history.size(); ++i)
        {
            ImGui::PushID((int)i);

            const Message& m = chat.history[i];
            if (m.role == "tool" || m.role == "notice")
            {
                ImGui::TextDisabled(m.role == "tool" ? "Tool" : "Notice");
                ImGui::SameLine();
                if (ImGui::SmallButton("Copy")) ImGui::SetClipboardText(m.content.c_str());
                SelectableWrappedText(m.content, true);
                ImGui::Spacing();
                ImGui::PopID();
                continue;
            }

            const bool isUser = (m.role == "user");
            if (isUser) ImGui::TextDisabled("You");
            else ImGui::TextColored(accent, "Luma");

            if (!m.content.empty())
            {
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.2f, 0.2f, 0.2f, 0.5f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.3f, 0.3f, 0.3f, 0.5f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
                if (ImGui::SmallButton("Copy")) ImGui::SetClipboardText(m.content.c_str());
                ImGui::PopStyleColor(4);
            }

            if (!isUser && m.content.empty() && generating)
            {
                ImGui::TextDisabled("Виконую...");
            }
            else
            {
                const size_t first = m.content.find_first_not_of(" \t\r\n");
                const bool looksLikeCall = !isUser && first != std::string::npos &&
                    (m.content[first] == '{' || m.content.compare(first, 3, "```") == 0);

                SelectableWrappedText(m.content, looksLikeCall);
            }

            ImGui::Spacing();
            ImGui::Spacing();
            ImGui::PopID();
        }

        if (generating)
        {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("%s", Chat::Activity());
            ImGui::PopTextWrapPos();
        }

        if (!chat.error.empty())
        {
            ImGui::PushID("chat_error");
            if (ImGui::SmallButton("Copy error")) ImGui::SetClipboardText(chat.error.c_str());
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.45f, 0.45f, 1.0f));
            SelectableWrappedText(chat.error, false);
            ImGui::PopStyleColor();
            ImGui::PopID();
        }
    }

    const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 40.0f;
    if (scrollToBottom) { ImGui::SetScrollHereY(1.0f); scrollToBottom = false; }
    else if (busy && atBottom) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();

    // --- Поле вводу ---
    const float gap         = 8.0f;
    const float modelWidth  = 145.0f;
    const float sendWidth   = 64.0f;
    const float promptWidth = std::max(80.0f, areaWidth - modelWidth - sendWidth - 2.0f * gap);

    ImGui::SetCursorPos(ImVec2(areaX, inputY));
    ImGui::SetNextItemWidth(promptWidth);

    if (busy) ImGui::BeginDisabled();
    if (Chat::ConsumeFocusRequest()) ImGui::SetKeyboardFocusHere();
    const bool enter = ImGui::InputTextWithHint("##LumaPrompt", "Ask Luma anything...", prompt, sizeof(prompt),
                                                ImGuiInputTextFlags_EnterReturnsTrue);

    ImGui::SameLine(0.0f, gap);
    ImGui::SetNextItemWidth(modelWidth);
    const char* modelNames[] = { "Local (Qwen3)", "Gemini Cloud", "Groq (120B)", "Groq (20B)" };
    ImGui::Combo("##Model", &modelIndex, modelNames, IM_ARRAYSIZE(modelNames));
    ImGui::SameLine(0.0f, gap);
    if (busy) ImGui::EndDisabled();

    if (generating)
    {
        if (ImGui::Button("Stop", ImVec2(sendWidth, 0.0f)))
            Chat::Stop(modelIndex);
    }
    else
    {
        const bool pendingConfirm = Chat::HasPendingConfirm();
        if (pendingConfirm) ImGui::BeginDisabled();
        const bool sendPressed = ImGui::Button("Send", ImVec2(sendWidth, 0.0f));
        if (pendingConfirm) ImGui::EndDisabled();

        if ((sendPressed || enter) && prompt[0] != '\0' && !pendingConfirm)
        {
            const std::string text = prompt;
            scrollToBottom = true;
            Chat::Submit(text, modelIndex);
            // Keep the prompt when Submit rejects it (model loading, missing key, etc.).
            {
                Chat::State& submitted = Chat::GetState();
                std::lock_guard<std::mutex> lock(submitted.mutex);
                if (submitted.error.empty()) prompt[0] = '\0';
            }
        }
    }

    ImGui::End();
}