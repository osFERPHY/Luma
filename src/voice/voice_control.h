#pragma once

#include <string>
#include <vector>

// Не-GUI логіка голосу: wake-слово «Лума», черга команд, вибір моделі Whisper, налаштування мікрофона.
// Сам запис і розпізнавання лишаються в voice_input.*
namespace VoiceCtl
{
    struct WhisperModelInfo
    {
        std::string name;
        std::string path;
        double      sizeMb = 0.0;
    };

    // Одноразова ініціалізація: колбеки VoiceInput, налаштування мікрофона, пошук моделей Whisper.
    void Init();

    // Щокадру: синхронізує g_isListening з реальним станом запису.
    void Update();

    // Голосова команда після слова «Лума» (з будь-якого потоку кладеться в чергу, забирати з UI-потоку).
    bool PopCommand(std::string& cmd);

    // --- Мікрофон ---
    void  ApplyMicSettings();        // застосовує Prefs (чутливість + пристрій) до VoiceInput
    float LevelPos(double rms);      // позиція рівня на шкалі 0..1 (логарифмічна)

    // --- Whisper ---
    void ScanWhisperModels();                           // перечитує models/ggml-*.bin
    const std::vector<WhisperModelInfo>& WhisperModels();
    const std::string& ActiveWhisper();                 // ім'я активної моделі ("" якщо немає)
    void ApplyWhisperChoice(bool announce);             // застосовує Prefs::whisperChoice
}
