#include "tools.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")

namespace fs = std::filesystem;

// ============================================================
// ДОПОМІЖНЕ
// ============================================================
namespace
{
    std::wstring Utf8ToWide(const std::string& s)
    {
        if (s.empty()) return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
        if (n <= 0) return {};
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
        return w;
    }

    std::string WideToUtf8(const std::wstring& w)
    {
        if (w.empty()) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::string s((size_t)n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
        return s;
    }

    std::string Trim(const std::string& s)
    {
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return {};
        const size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    }

    std::string Lower(std::string s)
    {
        for (char& c : s)
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        return s;
    }

    void AppendUtf8(std::string& out, unsigned cp)
    {
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
        else { out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
    }

    std::string UrlEncode(const std::string& s)
    {
        static const char* hex = "0123456789ABCDEF";
        std::string out;
        for (unsigned char c : s)
        {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                c == '-' || c == '_' || c == '.' || c == '~')
                out += (char)c;
            else if (c == ' ')
                out += '+';
            else
            {
                out += '%';
                out += hex[c >> 4];
                out += hex[c & 15];
            }
        }
        return out;
    }

    // ========================================================
    // Мінімальний JSON-парсер (достатній для {"tool":..,"args":{..}})
    // ========================================================
    struct JV
    {
        enum Type { Null, Bool, Num, Str, Obj, Arr } type = Null;
        std::string     s;        // для Str / Num / Bool
        std::vector<std::string> keys;   // для Obj
        std::vector<JV> items;           // значення Obj або елементи Arr

        const JV* Get(const char* key) const
        {
            if (type != Obj) return nullptr;
            for (size_t i = 0; i < keys.size(); ++i)
                if (keys[i] == key) return &items[i];
            return nullptr;
        }
    };

    struct JsonParser
    {
        const std::string& src;
        size_t i = 0;

        explicit JsonParser(const std::string& s) : src(s) {}

        void Ws() { while (i < src.size() && (src[i] == ' ' || src[i] == '\t' || src[i] == '\r' || src[i] == '\n')) ++i; }

        bool Lit(const char* word)
        {
            const size_t n = std::char_traits<char>::length(word);
            if (src.compare(i, n, word) != 0) return false;
            i += n;
            return true;
        }

        bool Hex4(unsigned& v)
        {
            if (i + 4 > src.size()) return false;
            v = 0;
            for (int k = 0; k < 4; ++k)
            {
                const char c = src[i + k];
                v <<= 4;
                if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
                else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
                else return false;
            }
            i += 4;
            return true;
        }

        bool String(std::string& out)
        {
            if (i >= src.size() || src[i] != '"') return false;
            ++i;
            while (i < src.size())
            {
                char c = src[i++];
                if (c == '"') return true;
                if (c != '\\') { out += c; continue; }
                if (i >= src.size()) return false;
                c = src[i++];
                switch (c)
                {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u':
                {
                    unsigned cp;
                    if (!Hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && src.compare(i, 2, "\\u") == 0)
                    {
                        const size_t save = i;
                        i += 2;
                        unsigned lo;
                        if (Hex4(lo) && lo >= 0xDC00 && lo < 0xE000)
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else
                            i = save;
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default: return false;
                }
            }
            return false;
        }

        bool Value(JV& v, int depth)
        {
            if (depth > 12) return false;
            Ws();
            if (i >= src.size()) return false;
            const char c = src[i];

            if (c == '"') { v.type = JV::Str; return String(v.s); }

            if (c == '{')
            {
                v.type = JV::Obj;
                ++i; Ws();
                if (i < src.size() && src[i] == '}') { ++i; return true; }
                for (;;)
                {
                    Ws();
                    std::string key;
                    if (!String(key)) return false;
                    Ws();
                    if (i >= src.size() || src[i] != ':') return false;
                    ++i;
                    JV child;
                    if (!Value(child, depth + 1)) return false;
                    v.keys.push_back(std::move(key));
                    v.items.push_back(std::move(child));
                    Ws();
                    if (i < src.size() && src[i] == ',') { ++i; continue; }
                    if (i < src.size() && src[i] == '}') { ++i; return true; }
                    return false;
                }
            }

            if (c == '[')
            {
                v.type = JV::Arr;
                ++i; Ws();
                if (i < src.size() && src[i] == ']') { ++i; return true; }
                for (;;)
                {
                    JV child;
                    if (!Value(child, depth + 1)) return false;
                    v.items.push_back(std::move(child));
                    Ws();
                    if (i < src.size() && src[i] == ',') { ++i; continue; }
                    if (i < src.size() && src[i] == ']') { ++i; return true; }
                    return false;
                }
            }

            if (Lit("true"))  { v.type = JV::Bool; v.s = "true";  return true; }
            if (Lit("false")) { v.type = JV::Bool; v.s = "false"; return true; }
            if (Lit("null"))  { v.type = JV::Null; return true; }

            const size_t start = i;
            while (i < src.size() && std::string("+-0123456789.eE").find(src[i]) != std::string::npos) ++i;
            if (i == start) return false;
            v.type = JV::Num;
            v.s = src.substr(start, i - start);
            return true;
        }
    };

    // ========================================================
    // Таймери
    // ========================================================
    struct TimerItem
    {
        std::string                           label;
        std::chrono::steady_clock::time_point due;
    };

    std::mutex             g_timerMutex;
    std::vector<TimerItem> g_timers;

    ActionSettings g_settings;
}

// ============================================================
// ActionSettings
// ============================================================
ToolMode ActionSettings::Get(const std::string& name) const
{
    auto it = modes.find(name);
    if (it != modes.end()) return it->second;
    if (const ToolInfo* info = Tools::Find(name)) return info->defaultMode;
    return ToolMode::Off;
}

// ============================================================
// СПИСОК ДІЙ
// ============================================================
const std::vector<ToolInfo>& Tools::All()
{
    static const std::vector<ToolInfo> tools =
    {
        { "get_time",
          "{}",
          "Get the current local date and time.",
          ToolMode::Allow },

        { "open_url",
          "{\"url\":\"https://...\"}",
          "Open a web page (http/https) in the default browser.",
          ToolMode::Ask },

        { "web_search",
          "{\"query\":\"...\"}",
          "Search the web in the default browser.",
          ToolMode::Ask },

        { "open_app",
          "{\"name\":\"discord\"}",
          "Launch an installed app by its English name (e.g. discord, steam, chrome, notepad). If it fails, the result lists known apps: retry with one of them.",
          ToolMode::Ask },

        { "set_timer",
          "{\"minutes\":\"5\",\"label\":\"...\"}",
          "Start a timer; Luma shows a notice in the chat when it ends.",
          ToolMode::Ask },

        { "create_note",
          "{\"text\":\"...\"}",
          "Append a note to notes.txt in Luma's data folder.",
          ToolMode::Ask },

        { "copy_to_clipboard",
          "{\"text\":\"...\"}",
          "Put text into the clipboard.",
          ToolMode::Ask },
    };
    return tools;
}

const ToolInfo* Tools::Find(const std::string& name)
{
    for (const ToolInfo& t : All())
        if (name == t.name) return &t;
    return nullptr;
}

// ============================================================
// НАЛАШТУВАННЯ (settings.ini у %APPDATA%\Luma)
// ============================================================
ActionSettings& Tools::Settings()
{
    return g_settings;
}

std::string Tools::DataDir()
{
    fs::path dir;
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) dir = fs::path(buf) / L"Luma";
    else
    {
        std::error_code ec;
        dir = fs::current_path(ec) / L"data";
    }

    std::error_code ec;
    fs::create_directories(dir, ec);
    return WideToUtf8(dir.wstring());
}

static fs::path DataPath(const char* file)
{
    return fs::path(Utf8ToWide(Tools::DataDir())) / file;
}

void Tools::LoadSettings()
{
    std::ifstream in(DataPath("settings.ini"));
    if (!in) return;

    std::string line;
    while (std::getline(in, line))
    {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = Trim(line.substr(0, eq));
        const std::string val = Trim(line.substr(eq + 1));
        if (val.empty()) continue;

        if (key == "enabled")
        {
            g_settings.enabled = (val != "0");
        }
        else if (Find(key))
        {
            const int m = std::atoi(val.c_str());
            if (m >= 0 && m <= 2) g_settings.modes[key] = (ToolMode)m;
        }
    }
}

void Tools::SaveSettings()
{
    std::ofstream out(DataPath("settings.ini"), std::ios::trunc);
    if (!out) return;

    out << "enabled=" << (g_settings.enabled ? 1 : 0) << "\n";
    for (const ToolInfo& t : All())
        out << t.name << "=" << (int)g_settings.Get(t.name) << "\n";
}

// ============================================================
// РОЗБІР ВІДПОВІДІ МОДЕЛІ
// ============================================================
bool Tools::ParseCall(const std::string& modelOutput, ToolCall& out)
{
    std::string text = Trim(modelOutput);

    // Модель іноді загортає JSON у ```json ... ```
    if (text.compare(0, 3, "```") == 0)
    {
        const size_t nl = text.find('\n');
        if (nl == std::string::npos) return false;
        text = Trim(text.substr(nl + 1));
        if (text.size() >= 3 && text.compare(text.size() - 3, 3, "```") == 0)
            text = Trim(text.substr(0, text.size() - 3));
    }

    // Це виклик дії лише коли ВСЯ відповідь — один JSON-об'єкт.
    if (text.size() < 2 || text.front() != '{' || text.back() != '}') return false;

    JsonParser parser(text);
    JV root;
    if (!parser.Value(root, 0) || root.type != JV::Obj) return false;
    parser.Ws();
    if (parser.i != text.size()) return false;

    const JV* tool = root.Get("tool");
    if (!tool) tool = root.Get("name");
    if (!tool || tool->type != JV::Str || tool->s.empty()) return false;

    ToolCall call;
    call.name = tool->s;

    const JV* args = root.Get("args");
    if (!args) args = root.Get("arguments");
    if (!args) args = root.Get("parameters");
    if (args && args->type == JV::Obj)
    {
        for (size_t i = 0; i < args->keys.size(); ++i)
        {
            const JV& v = args->items[i];
            if (v.type == JV::Str || v.type == JV::Num || v.type == JV::Bool)
                call.args[args->keys[i]] = v.s;
        }
    }

    out = std::move(call);
    return true;
}

// ============================================================
// ОПИС ДЛЯ ПІДТВЕРДЖЕННЯ
// ============================================================
static std::string Arg(const ToolCall& c, const char* key)
{
    auto it = c.args.find(key);
    return it == c.args.end() ? std::string() : it->second;
}

static std::string Shorten(const std::string& s, size_t max)
{
    if (s.size() <= max) return s;
    size_t cut = max;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) --cut;   // не рвемо UTF-8
    return s.substr(0, cut) + "...";
}

std::string Tools::Describe(const ToolCall& c)
{
    if (c.name == "get_time")          return "Read the current date and time";
    if (c.name == "open_url")          return "Open link: " + Shorten(Arg(c, "url"), 300);
    if (c.name == "web_search")        return "Search the web for: " + Shorten(Arg(c, "query"), 200);
    if (c.name == "open_app")          return "Launch app: " + Arg(c, "name");
    if (c.name == "set_timer")         return "Start timer: " + Arg(c, "minutes") + " min (" + Shorten(Arg(c, "label"), 80) + ")";
    if (c.name == "create_note")       return "Save note: " + Shorten(Arg(c, "text"), 300);
    if (c.name == "copy_to_clipboard") return "Copy to clipboard: " + Shorten(Arg(c, "text"), 300);

    std::string s = c.name;
    for (const auto& kv : c.args) s += " " + kv.first + "=" + Shorten(kv.second, 80);
    return s;
}

// ============================================================
// ВИКОНАННЯ
// ============================================================
static bool ShellOpen(const std::string& target)
{
    const std::wstring w = Utf8ToWide(target);
    if (w.empty()) return false;
    const HINSTANCE r = ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return (INT_PTR)r > 32;
}

static bool IsSafeWebUrl(const std::string& url)
{
    if (url.size() < 8 || url.size() > 2048) return false;
    const std::string l = Lower(url);
    if (l.compare(0, 7, "http://") != 0 && l.compare(0, 8, "https://") != 0) return false;
    for (unsigned char c : url)
        if (c <= 0x20 || c == '"' || c == '<' || c == '>' || c == '^' || c == '|') return false;
    return true;
}

static bool SetClipboardText(const std::string& text)
{
    const std::wstring w = Utf8ToWide(text);
    const SIZE_T bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) return false;

    void* p = GlobalLock(mem);
    if (!p) { GlobalFree(mem); return false; }
    memcpy(p, w.c_str(), bytes);
    GlobalUnlock(mem);

    if (!OpenClipboard(nullptr)) { GlobalFree(mem); return false; }
    EmptyClipboard();
    const bool ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
    if (!ok) GlobalFree(mem);
    CloseClipboard();
    return ok;
}


// ============================================================
// ЗАПУСК ПРОГРАМ: меню «Пуск» + apps.ini + вбудовані
// ============================================================
namespace
{
    struct AppEntry
    {
        std::string  key;     // нижній регістр, UTF-8
        std::wstring path;    // що запускати
        bool         custom;  // з apps.ini — пріоритетніші
    };

    std::vector<AppEntry> g_apps;
    bool                  g_appsLoaded = false;

    void ScanStartMenu(const fs::path& root)
    {
        std::error_code ec;
        if (root.empty() || !fs::exists(root, ec)) return;

        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
            std::error_code e2;
            if (!it->is_regular_file(e2)) continue;
            const fs::path& p = it->path();
            if (_wcsicmp(p.extension().wstring().c_str(), L".lnk") != 0) continue;

            std::string key = Lower(WideToUtf8(p.stem().wstring()));
            if (key.empty() || key.find("uninstall") != std::string::npos) continue;
            g_apps.push_back({ key, p.wstring(), false });
        }
    }

    fs::path EnvPath(const wchar_t* name)
    {
        wchar_t buf[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(name, buf, MAX_PATH);
        return (n > 0 && n < MAX_PATH) ? fs::path(buf) : fs::path();
    }

    void LoadApps()
    {
        g_apps.clear();

        // apps.ini: name=повний шлях до .exe (створюємо шаблон, якщо немає)
        const fs::path ini = DataPath("apps.ini");
        std::error_code ec;
        if (!fs::exists(ini, ec))
        {
            std::ofstream tpl(ini);
            tpl << "# Your own apps for Luma. One per line:  name=full path\n"
                   "# ddnet=C:\\Games\\DDNet\\DDNet.exe\n";
        }
        {
            std::ifstream in(ini);
            std::string line;
            while (std::getline(in, line))
            {
                line = Trim(line);
                if (line.empty() || line[0] == '#') continue;
                const size_t eq = line.find('=');
                if (eq == std::string::npos) continue;
                const std::string key = Lower(Trim(line.substr(0, eq)));
                const std::string val = Trim(line.substr(eq + 1));
                if (!key.empty() && !val.empty())
                    g_apps.push_back({ key, Utf8ToWide(val), true });
            }
        }

        // Вбудовані
        g_apps.push_back({ "notepad",      L"notepad.exe",  false });
        g_apps.push_back({ "calculator",   L"calc.exe",     false });
        g_apps.push_back({ "paint",        L"mspaint.exe",  false });
        g_apps.push_back({ "explorer",     L"explorer.exe", false });
        g_apps.push_back({ "task manager", L"taskmgr.exe",  false });
        g_apps.push_back({ "settings",     L"ms-settings:", false });

        // Усе, що встановлено в меню «Пуск»
        ScanStartMenu(EnvPath(L"APPDATA")     / L"Microsoft\\Windows\\Start Menu\\Programs");
        ScanStartMenu(EnvPath(L"ProgramData") / L"Microsoft\\Windows\\Start Menu\\Programs");

        g_appsLoaded = true;
    }

    std::string NormalizeAppName(std::string n)
    {
        n = Lower(Trim(n));
        if (n.size() > 4 && n.compare(n.size() - 4, 4, ".exe") == 0) n.resize(n.size() - 4);
        for (char& c : n) if (c == '_') c = ' ';

        static const std::pair<const char*, const char*> aliases[] = {
            { "діскорд", "discord" }, { "дискорд", "discord" }, { "стім", "steam" }, { "стим", "steam" },
            { "хром", "chrome" }, { "телеграм", "telegram" }, { "блокнот", "notepad" },
            { "калькулятор", "calculator" }, { "провідник", "explorer" }, { "налаштування", "settings" },
            { "calc", "calculator" }, { "mspaint", "paint" }, { "taskmgr", "task manager" },
        };
        for (const auto& a : aliases)
            if (n == a.first) return a.second;
        return n;
    }

    const AppEntry* FindApp(const std::string& q)
    {
        const AppEntry* best = nullptr;
        int bestScore = 1 << 30;
        for (const AppEntry& a : g_apps)
        {
            int score;
            if (a.key == q)                         score = 0;
            else if (a.key.compare(0, q.size(), q) == 0) score = 1000;
            else if (a.key.find(q) != std::string::npos) score = 2000;
            else continue;
            score += (int)a.key.size();
            if (a.custom) score -= 500;
            if (score < bestScore) { bestScore = score; best = &a; }
        }
        return best;
    }

    bool LaunchApp(const AppEntry& a)
    {
        std::wstring dir;
        std::error_code ec;
        const fs::path p(a.path);
        if (p.is_absolute() && _wcsicmp(p.extension().wstring().c_str(), L".exe") == 0)
            dir = p.parent_path().wstring();   // ігри часто потребують робочу папку

        const HINSTANCE r = ShellExecuteW(nullptr, L"open", a.path.c_str(), nullptr,
                                          dir.empty() ? nullptr : dir.c_str(), SW_SHOWNORMAL);
        return (INT_PTR)r > 32;
    }

    std::string KnownAppsList()
    {
        std::set<std::string> uniq;
        for (const AppEntry& a : g_apps) uniq.insert(a.key);
        std::string out;
        int n = 0;
        for (const std::string& k : uniq)
        {
            if (n++ >= 40) break;
            if (!out.empty()) out += ", ";
            out += k;
        }
        return out;
    }
}

std::string Tools::Execute(const ToolCall& c)
{
    if (c.name == "get_time")
    {
        const std::time_t t = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &t);
        char buf[96];
        std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S, %A", &tm);
        return std::string("OK: ") + buf;
    }

    if (c.name == "open_url")
    {
        const std::string url = Trim(Arg(c, "url"));
        if (!IsSafeWebUrl(url)) return "Error: only valid http/https URLs are allowed.";
        return ShellOpen(url) ? "OK: opened " + url : "Error: could not open the URL.";
    }

    if (c.name == "web_search")
    {
        const std::string q = Trim(Arg(c, "query"));
        if (q.empty() || q.size() > 300) return "Error: empty or too long query.";
        const std::string url = "https://www.google.com/search?q=" + UrlEncode(q);
        return ShellOpen(url) ? "OK: search opened for \"" + q + "\"" : "Error: could not open the browser.";
    }

    if (c.name == "open_app")
    {
        const std::string n = NormalizeAppName(Arg(c, "name"));
        if (n.empty() || n.find_first_of("\\/:") != std::string::npos)
            return "Error: give only an app name, not a path.";

        if (!g_appsLoaded) LoadApps();
        const AppEntry* app = FindApp(n);
        if (!app) { LoadApps(); app = FindApp(n); }   // могли встановити щойно

        if (!app)
            return "Error: app \"" + n + "\" not found. Known apps: " + KnownAppsList() +
                   ". The user can add it to apps.ini in " + DataDir() + ".";
        return LaunchApp(*app) ? "OK: launched " + app->key : "Error: could not launch " + app->key + ".";
    }

    if (c.name == "set_timer")
    {
        double minutes = std::atof(Arg(c, "minutes").c_str());
        if (!(minutes > 0.0)) return "Error: 'minutes' must be a positive number.";
        minutes = std::min(minutes, 1440.0);

        std::string label = Trim(Arg(c, "label"));
        if (label.empty()) label = "Timer";
        label = Shorten(label, 80);

        TimerItem item;
        item.label = label;
        item.due = std::chrono::steady_clock::now() +
                   std::chrono::milliseconds((long long)(minutes * 60.0 * 1000.0));
        {
            std::lock_guard<std::mutex> lock(g_timerMutex);
            g_timers.push_back(std::move(item));
        }

        std::ostringstream ss;
        ss << "OK: timer \"" << label << "\" set for " << minutes << " min";
        return ss.str();
    }

    if (c.name == "create_note")
    {
        const std::string text = Trim(Arg(c, "text"));
        if (text.empty() || text.size() > 4000) return "Error: empty or too long note.";

        std::ofstream out(DataPath("notes.txt"), std::ios::app | std::ios::binary);
        if (!out) return "Error: could not write notes.txt.";

        const std::time_t t = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &t);
        char stamp[32];
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M", &tm);
        out << "[" << stamp << "] " << text << "\n";
        return "OK: note saved";
    }

    if (c.name == "copy_to_clipboard")
    {
        const std::string text = Arg(c, "text");
        if (text.empty() || text.size() > 20000) return "Error: empty or too long text.";
        return SetClipboardText(text) ? "OK: copied to clipboard" : "Error: clipboard is busy.";
    }

    return "Error: unknown tool.";
}

// ============================================================
// ТАЙМЕРИ
// ============================================================
std::vector<std::string> Tools::PollFinishedTimers()
{
    std::vector<std::string> done;
    std::lock_guard<std::mutex> lock(g_timerMutex);
    if (g_timers.empty()) return done;

    const auto now = std::chrono::steady_clock::now();
    for (size_t i = 0; i < g_timers.size();)
    {
        if (g_timers[i].due <= now)
        {
            done.push_back(g_timers[i].label);
            g_timers.erase(g_timers.begin() + (long long)i);
        }
        else ++i;
    }
    return done;
}