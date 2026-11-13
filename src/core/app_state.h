#pragma once
#include <atomic>

// Глобальні прапорці для зв'язку між WinAPI (хоткеї) та ImGui (інтерфейс)
extern std::atomic<bool> g_isListening;
extern std::atomic<bool> g_appShouldClose;