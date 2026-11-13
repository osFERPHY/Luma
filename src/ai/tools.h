#pragma once

#include <map>
#include <string>
#include <vector>

// Режим дозволу для дії.
enum class ToolMode : int
{
    Off   = 0,   // ніколи
    Ask   = 1,   // питати щоразу
    Allow = 2    // виконувати без питань
};

// Виклик дії, розпарсений з відповіді моделі.
struct ToolCall
{
    std::string                        name;
    std::map<std::string, std::string> args;
};

// Опис дії (для system prompt і вікна Settings).
struct ToolInfo
{
    const char* name;
    const char* argsHint;      // наприклад {"url":"..."}
    const char* description;
    ToolMode    defaultMode;
};

struct ActionSettings
{
    bool                            enabled = true;
    std::map<std::string, ToolMode> modes;   // перевизначені користувачем

    // Режим для дії (з урахуванням значення за замовчуванням).
    ToolMode Get(const std::string& name) const;
};

namespace Tools
{
    const std::vector<ToolInfo>& All();
    const ToolInfo*              Find(const std::string& name);

    ActionSettings& Settings();
    void            LoadSettings();
    void            SaveSettings();

    // %APPDATA%\Luma (там лежать settings.ini і notes.txt)
    std::string DataDir();

    // Розбирає відповідь моделі. true — якщо вся відповідь є JSON-викликом дії.
    bool ParseCall(const std::string& modelOutput, ToolCall& out);

    // Короткий опис дії для вікна підтвердження.
    std::string Describe(const ToolCall& call);

    // Виконує дію (UI-потік). Повертає текст результату для моделі.
    std::string Execute(const ToolCall& call);

    // Назви таймерів, що спрацювали з останнього виклику.
    std::vector<std::string> PollFinishedTimers();
}