#pragma once

#include <string>

// Налаштування інтерфейсу й голосу, що зберігаються в voice.ini (папка даних Luma).
namespace Prefs
{
    struct Data
    {
        bool        adultSites     = true;    // 18+ режим
        int         micSensitivity = 45;      // 0..100, більше = чутливіше
        std::string micDevice;                // "" = системний мікрофон
        std::string whisperChoice  = "auto";  // "auto" або ім'я файлу ggml-*.bin
    };

    Data& Get();

    void LoadAll();      // безпечно викликати багато разів: читає файл лише раз
    void SaveUi();       // adultSites
    void SaveMic();      // micSensitivity + micDevice
    void SaveWhisper();  // whisperChoice
}
