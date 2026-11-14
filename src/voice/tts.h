#pragma once
#include <string>

// Мінімальний TTS на вбудованому Windows SAPI: без сторонніх DLL і моделей.
namespace Tts {
    void Init();                                  // запускає робочий потік (швидко, не блокує)
    void Shutdown();                              // викликати перед виходом з програми
    void Speak(const std::string& utf8Text);      // нова фраза перериває попередню
    void Stop();                                  // зупинити озвучення
    bool IsReady();                               // SAPI піднявся
    bool IsSpeaking();
    std::string VoiceName();                      // назва голосу для UI (порожньо, якщо ще не обрано)
    void SetRate(int rate);                       // -10 (повільно) .. 10 (швидко), 0 = норма
}