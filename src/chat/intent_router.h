#pragma once

#include "tools/tools.h"   // struct ToolCall

#include <string>

// Розпізнає прості команди без участі моделі, щоб поведінка була передбачуваною:
//   «відкрий ютуб», «запусти дискорд», «зайди на upwork.com»  -> open_url / open_app
//   «пошукай котів», «знайди рецепт борщу», «розкажи про Київ» -> web_search
//   «знайди на ютубі lofi»                                     -> пошук на YouTube
//   «знайди файл звіт»                                         -> search_and_open
// Якщо команда незрозуміла або складна («відкрий ютуб і діскорд»), повертає false,
// і запит іде до моделі як зазвичай.
namespace IntentRouter
{
    bool Route(const std::string& utf8Text, ToolCall& out);
}