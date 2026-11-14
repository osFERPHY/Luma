#pragma once

#include "llm/local_model.h"   // struct Message
#include "tools/tools.h"         // struct ToolCall

#include <mutex>
#include <string>
#include <vector>

// Уся не-GUI логіка чату: стан розмови, завантаження моделей, генерація
// (Local / Gemini / Groq) і виконання інструментів із підтвердженням.
// Викликати з UI-потоку; колбеки генерації самі синхронізуються через State::mutex.
namespace Chat
{
    struct State
    {
        std::mutex           mutex;
        std::vector<Message> history;   // ролі: user, assistant, tool, notice
        std::string          error;
    };

    // Живе до кінця програми (навмисно не знищується), тож його безпечно чіпати з будь-яких потоків.
    State& GetState();

    void Init();                 // запускає фонове завантаження локальної моделі (викликати щокадру безпечно)
    bool IsModelLoading();

    void AddHistory(const char* role, const std::string& text);
    void SetError(const std::string& text);

    // Щокадру: таймери, перевірка відповіді моделі на виклик інструмента.
    // Повертає true, якщо в чат додалися нові службові рядки (UI має прокрутити вниз).
    bool Update(int modelIndex);

    void Submit(const std::string& text, int modelIndex);   // 0 = Local, 1 = Gemini, 2 = Groq
    void Stop(int modelIndex);
    void NewChat();

    bool IsGenerating();
    const char* Activity(); // UI status; call on the UI thread.
    bool HasPendingConfirm();
    bool ConsumeFocusRequest();  // true один раз після завершення відповіді

    // Підтвердження дії
    bool ConsumeOpenConfirm();   // true один раз, коли треба відкрити вікно підтвердження
    const ToolCall& PendingCall();
    enum class ConfirmChoice { AllowOnce, AlwaysAllow, Deny };
    void ResolveConfirm(ConfirmChoice choice, int modelIndex);
}
