#pragma once

// Дрібні допоміжні функції для рядків і шляхів (UTF-8 <-> UTF-16, hex, пошук папки вгору).
// Усе inline, окремий .cpp не потрібен.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <string>

namespace TextUtil
{
    inline std::string Trim(const std::string& s)
    {
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return {};
        const size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    }

    inline std::wstring Utf8ToWide(const std::string& s)
    {
        if (s.empty()) return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
        if (n <= 0) return {};
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
        return w;
    }

    inline std::string WideToUtf8(const std::wstring& w)
    {
        if (w.empty()) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::string s((size_t)n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
        return s;
    }

    // Ini зберігається в ANSI, тому рядки з кирилицею кладемо як hex від UTF-8.
    inline std::string ToHex(const std::string& s)
    {
        static const char* d = "0123456789abcdef";
        std::string o;
        for (unsigned char c : s) { o += d[c >> 4]; o += d[c & 15]; }
        return o;
    }

    inline std::string FromHex(const std::string& h)
    {
        auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1); };
        std::string o;
        for (size_t i = 0; i + 1 < h.size(); i += 2)
        {
            const int a = v(h[i]), b = v(h[i + 1]);
            if (a < 0 || b < 0) return {};
            o += static_cast<char>(a * 16 + b);
        }
        return o;
    }

    // Шукає папку relative у поточній директорії та в батьківських (до 6 рівнів).
    inline std::string FindUpwardsDir(const std::string& relative)
    {
        char cwd[MAX_PATH] = {};
        const DWORD n = GetCurrentDirectoryA(MAX_PATH, cwd);
        if (n == 0 || n >= MAX_PATH) return {};

        std::string dir = cwd;
        for (int i = 0; i < 6; ++i)
        {
            const std::string candidate = dir + "\\" + relative;
            const DWORD attr = GetFileAttributesA(candidate.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
                return candidate;

            const size_t slash = dir.find_last_of("\\/");
            if (slash == std::string::npos || slash == 0) break;
            dir.resize(slash);
        }
        return {};
    }
}
