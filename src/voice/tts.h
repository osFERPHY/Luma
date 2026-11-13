#pragma once
#include <string>

namespace Tts {
    // Асинхронно: не блокує UI. Нова фраза перериває попередню.
    // voice — назва голосу на сервері holos-tts-core (клон або пресет, напр. "Speaker_43").
    void Speak(const std::string& utf8Text, const std::string& voice = "Speaker_43");
    void Stop();
}