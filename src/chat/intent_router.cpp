#include "chat/intent_router.h"
#include "settings/prefs.h"
#include "util/text_utils.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace
{
    using Tokens = std::vector<std::wstring>;

    // ============================================================
    // ТОКЕНІЗАЦІЯ І ЗБІГ СЛІВ
    // ============================================================
    std::wstring Lower(std::wstring w)
    {
        if (!w.empty()) CharLowerBuffW(&w[0], (DWORD)w.size());
        return w;
    }

    bool IsPunct(wchar_t c)
    {
        return c != 0 && wcschr(L".!?:;\"'()[]{}«»“”…—–-", c) != nullptr;
    }

    Tokens Split(const std::wstring& s)
    {
        Tokens out;
        std::wstring cur;
        auto flush = [&]()
        {
            size_t a = 0, b = cur.size();
            while (a < b && IsPunct(cur[a])) ++a;
            while (b > a && IsPunct(cur[b - 1])) --b;
            if (b > a) out.push_back(cur.substr(a, b - a));
            cur.clear();
        };
        for (wchar_t c : s)
        {
            if (iswspace(c) || c == L',') flush();
            else cur += c;
        }
        flush();
        return out;
    }

    // Слово збігається з шаблоном: для коротких (<4 літер) — точно, для довгих — з префіксом
    // і до 3 зайвих літер у кінці (відмінки й форми: «ютуб», «ютубі», «ютуба»).
    bool WordMatches(const std::wstring& alias, const std::wstring& tok)
    {
        if (alias.size() < 4) return alias == tok;
        if (tok.size() < alias.size() || tok.size() > alias.size() + 3) return false;
        return tok.compare(0, alias.size(), alias) == 0;
    }

    bool SeqMatchesAt(const Tokens& t, size_t pos, const Tokens& seq)
    {
        if (seq.empty() || pos + seq.size() > t.size()) return false;
        for (size_t i = 0; i < seq.size(); ++i)
            if (!WordMatches(seq[i], t[pos + i])) return false;
        return true;
    }

    std::vector<Tokens> BuildSeqs(std::initializer_list<const wchar_t*> list)
    {
        std::vector<Tokens> out;
        for (const wchar_t* s : list) out.push_back(Split(Lower(s)));
        return out;
    }

    std::wstring Join(const Tokens& t, size_t from)
    {
        std::wstring r;
        for (size_t i = from; i < t.size(); ++i)
        {
            if (!r.empty()) r += L' ';
            r += t[i];
        }
        return r;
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
            else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
        }
        return out;
    }

    // ============================================================
    // ДІЄСЛОВА
    // ============================================================
    // Довші послідовності — раніше за коротші.
    const std::vector<Tokens>& OpenVerbs()
    {
        static const std::vector<Tokens> v = BuildSeqs({
            L"зайди на", L"зайди в", L"зайди до", L"зайти на", L"перейди на", L"перейди до", L"перейди в",
            L"go to",
            L"відкрий", L"відкрити", L"відкривай", L"відчини", L"відчинити", L"відвідай",
            L"запусти", L"запустити", L"запускай",
            L"увімкни", L"ввімкни", L"включи", L"включити",
            L"открой", L"открыть",
            L"open", L"launch", L"run", L"start",
        });
        return v;
    }

    const std::vector<Tokens>& SearchVerbs()
    {
        static const std::vector<Tokens> v = BuildSeqs({
            L"розкажи мені про", L"розкажи про", L"расскажи мне о", L"расскажи мне про", L"расскажи про", L"расскажи о",
            L"tell me about", L"look up",
            L"дізнайся про", L"дізнайся", L"узнай про",
            L"пошукай", L"пошук", L"шукай", L"шукати", L"знайди", L"знайти",
            L"найди", L"найти", L"поищи", L"ищи",
            L"загугли", L"погугли", L"нагугли", L"гугли",
            L"search", L"google", L"find",
        });
        return v;
    }

    bool IsLeadFiller(const std::wstring& w)
    {
        static const std::set<std::wstring> exact = {
            L"будь", L"ласка", L"будь-ласка", L"please", L"пліз", L"ну", L"слухай", L"давай",
            L"hey", L"гей", L"ей", L"а", L"і", L"и", L"окей", L"ок",
        };
        if (exact.count(w)) return true;
        return WordMatches(L"luma", w) || WordMatches(L"лума", w) || WordMatches(L"люма", w) || WordMatches(L"льюма", w);
    }

    bool IsOpenStopWord(const std::wstring& w)
    {
        static const std::set<std::wstring> stop = {
            L"мені", L"мне", L"сайт", L"сайту", L"сторінку", L"сторінка", L"програму", L"додаток",
            L"браузері", L"браузер", L"будь", L"ласка", L"будь-ласка", L"please", L"пліз",
            L"на", L"в", L"у", L"до", L"швидко", L"ось", L"the", L"a", L"to", L"site", L"website", L"app",
        };
        return stop.count(w) > 0;
    }

    const std::vector<Tokens>& QueryFillers()
    {
        static const std::vector<Tokens> v = BuildSeqs({
            L"в інтернеті", L"у інтернеті", L"в інеті", L"в мережі", L"у мережі",
            L"в гуглі", L"у гуглі", L"в google", L"у google", L"в сети", L"в интернете",
            L"інформацію про", L"інформацію", L"інфу про", L"інфу",
            L"информацию о", L"информацию про", L"информацию",
            L"мені", L"мне", L"про",
        });
        return v;
    }

    const std::vector<Tokens>& TrailFillers()
    {
        static const std::vector<Tokens> v = BuildSeqs({ L"будь ласка", L"будь-ласка", L"please", L"пліз" });
        return v;
    }

    // ============================================================
    // САЙТИ І ПРОГРАМИ
    // ============================================================
    struct Entry
    {
        std::vector<std::wstring> aliases;
        bool        isApp;
        std::string value;   // URL або ім'я для open_app
        bool        adult;
    };

    const std::vector<Entry>& BuiltIn()
    {
        static const std::vector<Entry> v = {
            // --- сайти ---
            { { L"ютуб", L"ютюб", L"юутуб", L"youtube", L"you tube" }, false, "https://www.youtube.com", false },
            { { L"чатгпт", L"чат гпт", L"chatgpt", L"чат gpt" }, false, "https://chatgpt.com", false },
            { { L"gemini", L"джеміні", L"джемині" }, false, "https://gemini.google.com", false },
            { { L"claude", L"клод" }, false, "https://claude.ai", false },
            { { L"deepseek", L"діпсік", L"дипсик" }, false, "https://chat.deepseek.com", false },
            { { L"grok", L"грок" }, false, "https://grok.com", false },
            { { L"copilot", L"копайлот" }, false, "https://copilot.microsoft.com", false },
            { { L"github", L"гітхаб", L"гитхаб" }, false, "https://github.com", false },
            { { L"stackoverflow", L"stack overflow", L"стековерфлоу", L"стек оверфлоу" }, false, "https://stackoverflow.com", false },
            { { L"notion", L"ноушн" }, false, "https://notion.so", false },
            { { L"upwork", L"апворк" }, false, "https://www.upwork.com", false },
            { { L"fiverr", L"файвер" }, false, "https://www.fiverr.com", false },
            { { L"freelancehunt", L"фрілансхант" }, false, "https://freelancehunt.com", false },
            { { L"freelance.ua" }, false, "https://freelance.ua", false },
            { { L"chess.com", L"chess", L"чесс" }, false, "https://chess.com", false },
            { { L"lichess", L"лічес", L"лічесс" }, false, "https://lichess.org", false },
            { { L"fastcup" }, false, "https://fastcup.net", false },
            { { L"twitch", L"твіч" }, false, "https://twitch.tv", false },
            { { L"telegram", L"телеграм", L"телега" }, false, "https://web.telegram.org", false },
            { { L"tiktok", L"тікток" }, false, "https://tiktok.com", false },
            { { L"soundcloud", L"саундклауд" }, false, "https://soundcloud.com", false },
            { { L"instagram", L"інстаграм", L"інста" }, false, "https://instagram.com", false },
            { { L"facebook", L"фейсбук" }, false, "https://facebook.com", false },
            { { L"twitter", L"твіттер", L"твітер" }, false, "https://x.com", false },
            { { L"reddit", L"реддіт" }, false, "https://reddit.com", false },
            { { L"spotify", L"спотіфай", L"спотифай" }, false, "https://open.spotify.com", false },
            { { L"netflix", L"нетфлікс" }, false, "https://netflix.com", false },
            { { L"megogo", L"мегого" }, false, "https://megogo.net", false },
            { { L"google", L"гугл" }, false, "https://www.google.com", false },
            { { L"gmail", L"джімейл", L"гмейл" }, false, "https://mail.google.com", false },
            { { L"wikipedia", L"вікіпедія", L"википедия" }, false, "https://uk.wikipedia.org", false },

            // --- 18+ (працюють лише коли увімкнено 18+ режим у налаштуваннях) ---
            { { L"pornhub", L"порнхаб", L"порнохаб", L"пронхаб", L"пххаб", L"пхаб" }, false, "https://www.pornhub.com", true },
            { { L"xvideos", L"ікс відеос" }, false, "https://www.xvideos.com", true },
            { { L"xhamster", L"хомстер" }, false, "https://xhamster.com", true },

            // --- програми на ПК ---
            { { L"discord", L"дискорд", L"діскорд" }, true, "discord", false },
            { { L"steam", L"стім", L"стим" }, true, "steam", false },
            { { L"chrome", L"хром", L"гугл хром" }, true, "chrome", false },
            { { L"notepad", L"блокнот" }, true, "notepad", false },
            { { L"calculator", L"калькулятор" }, true, "calculator", false },
            { { L"paint", L"пейнт" }, true, "paint", false },
            { { L"explorer", L"провідник", L"проводник" }, true, "explorer", false },
            { { L"task manager", L"диспетчер задач" }, true, "task manager", false },
        };
        return v;
    }

    // Свої сайти: файл sites.ini у папці даних Luma, рядки виду  назва=адреса
    struct UserSite { std::wstring alias; std::string url; };

    std::vector<UserSite> LoadUserSites()
    {
        namespace fs = std::filesystem;
        std::vector<UserSite> out;

        const fs::path path = fs::path(TextUtil::Utf8ToWide(Tools::DataDir())) / L"sites.ini";
        std::error_code ec;
        if (!fs::exists(path, ec))
        {
            std::ofstream tpl(path);
            tpl << "# Свої сайти для Luma. Один на рядок:  назва=адреса\n"
                << "# приклад:  мій сайт=https://example.com\n";
            return out;
        }

        std::ifstream in(path);
        std::string line;
        while (std::getline(in, line))
        {
            line = TextUtil::Trim(line);
            if (line.empty() || line[0] == '#') continue;
            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;

            const std::string key = TextUtil::Trim(line.substr(0, eq));
            std::string val = TextUtil::Trim(line.substr(eq + 1));
            if (key.empty() || val.empty()) continue;
            if (val.rfind("http", 0) != 0) val = "https://" + val;
            out.push_back({ TextUtil::Utf8ToWide(key), val });
        }
        return out;
    }

    bool LooksLikeDomain(const std::wstring& tok)
    {
        if (tok.rfind(L"http", 0) == 0 && tok.find(L"://") != std::wstring::npos) return true;

        const size_t dot = tok.rfind(L'.');
        if (dot == std::wstring::npos || dot == 0 || tok.size() - dot - 1 < 2) return false;
        for (wchar_t c : tok)
            if (c >= 128 || c == L'@') return false;
        return true;
    }

    // ============================================================
    // «ВІДКРИЙ ...»
    // ============================================================
    bool RouteOpen(const Tokens& t, size_t from, ToolCall& out)
    {
        const Tokens rest(t.begin() + (std::ptrdiff_t)from, t.end());
        if (rest.empty()) return false;

        // The user used "відкрий порно" for Pornhub. Handle this exact,
        // simple request without asking the model; do not swallow extra steps.
        if (rest.size() == 1 && rest[0] == L"порно") {
            if (!Prefs::Get().adultSites) return false;
            ToolCall call;
            call.name = "open_url";
            call.args["url"] = "https://www.pornhub.com";
            out = std::move(call);
            return true;
        }

        struct Match { size_t start, len; bool isApp; std::string value; bool adult; };
        std::vector<Match> matches;

        auto scan = [&](const std::vector<std::wstring>& aliases, bool isApp, const std::string& value, bool adult)
        {
            for (const std::wstring& a : aliases)
            {
                const Tokens seq = Split(Lower(a));
                if (seq.empty()) continue;
                for (size_t i = 0; i + seq.size() <= rest.size(); ++i)
                    if (SeqMatchesAt(rest, i, seq))
                        matches.push_back({ i, seq.size(), isApp, value, adult });
            }
        };

        for (const Entry& e : BuiltIn()) scan(e.aliases, e.isApp, e.value, e.adult);
        for (const UserSite& s : LoadUserSites()) scan({ s.alias }, false, s.url, false);

        // Довші збіги мають пріоритет («гугл хром» важливіше за «гугл»).
        std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b)
        {
            return a.len != b.len ? a.len > b.len : a.start < b.start;
        });

        std::vector<bool> used(rest.size(), false);
        std::set<std::pair<bool, std::string>> distinct;
        Match chosen{};
        bool haveChosen = false;

        for (const Match& m : matches)
        {
            bool overlap = false;
            for (size_t k = m.start; k < m.start + m.len; ++k)
                if (used[k]) { overlap = true; break; }
            if (overlap) continue;

            for (size_t k = m.start; k < m.start + m.len; ++k) used[k] = true;
            distinct.insert({ m.isApp, m.value });
            chosen = m;
            haveChosen = true;
        }

        if (distinct.size() > 1) return false;   // «відкрий ютуб і дискорд» — нехай вирішує модель

        if (!haveChosen)
        {
            // Адреса сайту прямо в команді: «відкрий upwork.com»
            for (size_t i = 0; i < rest.size(); ++i)
            {
                if (!LooksLikeDomain(rest[i])) continue;
                const std::string tok = TextUtil::WideToUtf8(rest[i]);
                chosen = { i, 1, false, tok.rfind("http", 0) == 0 ? tok : "https://" + tok, false };
                used[i] = true;
                haveChosen = true;
                break;
            }
        }
        if (!haveChosen) return false;

        if (chosen.adult && !Prefs::Get().adultSites) return false;

        // Забагато невпізнаного в команді — це складний запит, віддаємо моделі.
        int unmatched = 0;
        for (size_t i = 0; i < rest.size(); ++i)
            if (!used[i] && !IsOpenStopWord(rest[i])) ++unmatched;
        if (unmatched > 1) return false;

        ToolCall call;
        if (chosen.isApp) { call.name = "open_app"; call.args["name"] = chosen.value; }
        else              { call.name = "open_url"; call.args["url"]  = chosen.value; }
        out = std::move(call);
        return true;
    }

    // ============================================================
    // «ПОШУКАЙ ...»
    // ============================================================
    bool RouteSearch(const Tokens& t, size_t from, ToolCall& out)
    {
        Tokens rest(t.begin() + (std::ptrdiff_t)from, t.end());

        // Прибираємо «в інтернеті», «мені», «про», «інформацію про» ...
        for (bool again = true; again && !rest.empty();)
        {
            again = false;
            for (const Tokens& f : QueryFillers())
            {
                if (SeqMatchesAt(rest, 0, f))
                {
                    rest.erase(rest.begin(), rest.begin() + (std::ptrdiff_t)f.size());
                    again = true;
                    break;
                }
            }
        }
        for (const Tokens& f : TrailFillers())
        {
            if (rest.size() >= f.size() && SeqMatchesAt(rest, rest.size() - f.size(), f))
            {
                rest.resize(rest.size() - f.size());
                break;
            }
        }
        if (rest.empty()) return false;

        // «знайди файл звіт»
        if (rest.size() >= 2 && (WordMatches(L"файл", rest[0]) || rest[0] == L"file"))
        {
            ToolCall call;
            call.name = "search_and_open";
            call.args["filename"] = TextUtil::WideToUtf8(Join(rest, 1));
            out = std::move(call);
            return true;
        }

        // «знайди на ютубі котики» -> пошук усередині YouTube
        if (rest.size() >= 3 && (rest[0] == L"на" || rest[0] == L"в" || rest[0] == L"у") &&
            (WordMatches(L"ютуб", rest[1]) || WordMatches(L"ютюб", rest[1]) || WordMatches(L"youtube", rest[1])))
        {
            ToolCall call;
            call.name = "open_url";
            call.args["url"] = "https://www.youtube.com/results?search_query=" +
                               UrlEncode(TextUtil::WideToUtf8(Join(rest, 2)));
            out = std::move(call);
            return true;
        }

        ToolCall call;
        call.name = "web_search";
        call.args["query"] = TextUtil::WideToUtf8(Join(rest, 0));
        out = std::move(call);
        return true;
    }
}

namespace IntentRouter
{
bool Route(const std::string& utf8Text, ToolCall& out)
{
    const Tokens t = Split(Lower(TextUtil::Utf8ToWide(utf8Text)));

    size_t pos = 0;
    while (pos < t.size() && IsLeadFiller(t[pos])) ++pos;
    if (pos >= t.size()) return false;

    for (const Tokens& verb : OpenVerbs())
        if (SeqMatchesAt(t, pos, verb))
            return RouteOpen(t, pos + verb.size(), out);

    // Also recognize the exact two-word inverse order: "порно відкрий",
    // "ютуб відкрий". Do not consume compound or multi-word requests here.
    if (t.size() == pos + 2) {
        for (const Tokens& verb : OpenVerbs()) {
            if (verb.size() == 1 && SeqMatchesAt(t, pos + 1, verb)) {
                Tokens target{t[pos]};
                return RouteOpen(target, 0, out);
            }
        }
    }

    for (const Tokens& verb : SearchVerbs())
        if (SeqMatchesAt(t, pos, verb))
            return RouteSearch(t, pos + verb.size(), out);

    return false;
}
}