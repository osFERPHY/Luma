#include "settings/prefs.h"
#include "util/text_utils.h"
#include "tools/tools.h"

#include <algorithm>

namespace
{
    Prefs::Data g_data;
    bool        g_loaded = false;

    std::wstring IniPath()
    {
        return TextUtil::Utf8ToWide(Tools::DataDir() + "\\voice.ini");
    }
}

namespace Prefs
{
    Data& Get() { return g_data; }

    void LoadAll()
    {
        if (g_loaded) return;
        g_loaded = true;

        const std::wstring ini = IniPath();

        g_data.adultSites = GetPrivateProfileIntW(L"ui", L"adult_sites", 1, ini.c_str()) != 0;

        g_data.micSensitivity = std::clamp((int)GetPrivateProfileIntW(L"voice", L"mic_sens", 45, ini.c_str()), 0, 100);

        wchar_t dev[1024] = {};
        GetPrivateProfileStringW(L"voice", L"mic_device_hex", L"", dev, 1024, ini.c_str());
        g_data.micDevice = TextUtil::FromHex(TextUtil::WideToUtf8(dev));

        wchar_t model[260] = {};
        GetPrivateProfileStringW(L"voice", L"whisper_model", L"auto", model, 260, ini.c_str());
        g_data.whisperChoice = TextUtil::WideToUtf8(model);
        if (g_data.whisperChoice.empty()) g_data.whisperChoice = "auto";
    }

    void SaveUi()
    {
        WritePrivateProfileStringW(L"ui", L"adult_sites", g_data.adultSites ? L"1" : L"0", IniPath().c_str());
    }

    void SaveMic()
    {
        const std::wstring ini = IniPath();
        WritePrivateProfileStringW(L"voice", L"mic_sens", std::to_wstring(g_data.micSensitivity).c_str(), ini.c_str());
        WritePrivateProfileStringW(L"voice", L"mic_device_hex",
                                   TextUtil::Utf8ToWide(TextUtil::ToHex(g_data.micDevice)).c_str(), ini.c_str());
    }

    void SaveWhisper()
    {
        WritePrivateProfileStringW(L"voice", L"whisper_model",
                                   TextUtil::Utf8ToWide(g_data.whisperChoice).c_str(), IniPath().c_str());
    }
}
