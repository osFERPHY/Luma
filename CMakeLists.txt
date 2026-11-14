cmake_minimum_required(VERSION 3.20)

project(Luma LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Якщо тип збірки не заданий (наприклад, у командному рядку) — беремо Release.
# CLion передає тип сам (Debug/Release), тому на профілі це не впливає.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# char8_t в C++20 для MSVC (потрібно для llama.cpp) + UTF-8 у вихідному коді
if(MSVC)
    add_compile_options(/utf-8 /Zc:char8_t-)
endif()

# ==========================================
# llama.cpp
# ==========================================
set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_SERVER OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

add_subdirectory(deps/llama.cpp)

# ==========================================
# whisper.cpp
# ==========================================
set(WHISPER_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(WHISPER_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)

add_subdirectory(deps/whisper.cpp)

# ==========================================
# ImGui
# ==========================================
set(IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/imgui")

# ==========================================
# Luma: файли по модулях
# ==========================================
set(LUMA_APP
        src/main.cpp
)

set(LUMA_UI
        src/ui/luma_ui.cpp
)

set(LUMA_CHAT
        src/chat/chat_controller.cpp
        src/chat/intent_router.cpp
)

set(LUMA_LLM
        src/llm/local_model.cpp
        src/llm/gemini_provider.cpp
        src/llm/groq_provider.cpp
)

set(LUMA_TOOLS
        src/tools/tools.cpp
)

set(LUMA_VOICE
        src/voice/voice_input.cpp
        src/voice/voice_control.cpp
        # src/voice/tts.cpp   # розкоментуйте, коли підключимо озвучення відповідей
)

set(LUMA_SETTINGS
        src/settings/prefs.cpp
)

set(LUMA_IMGUI
        ${IMGUI_DIR}/imgui.cpp
        ${IMGUI_DIR}/imgui_draw.cpp
        ${IMGUI_DIR}/imgui_tables.cpp
        ${IMGUI_DIR}/imgui_widgets.cpp
        ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
        ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
)

add_executable(Luma WIN32
        ${LUMA_APP}
        ${LUMA_UI}
        ${LUMA_CHAT}
        ${LUMA_LLM}
        ${LUMA_TOOLS}
        ${LUMA_VOICE}
        ${LUMA_SETTINGS}
        ${LUMA_IMGUI}
)

# Групи в IDE повторюють структуру папок
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}/src" PREFIX "src" FILES
        ${LUMA_APP} ${LUMA_UI} ${LUMA_CHAT} ${LUMA_LLM}
        ${LUMA_TOOLS} ${LUMA_VOICE} ${LUMA_SETTINGS})

target_include_directories(Luma PRIVATE
        # корінь src: дозволяє #include "chat/chat_controller.h" без "../"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${IMGUI_DIR}"
        "${IMGUI_DIR}/backends"
        "${CMAKE_CURRENT_SOURCE_DIR}/deps/llama.cpp/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/deps/whisper.cpp/include"
)

target_link_libraries(Luma PRIVATE
        d3d11
        dxgi
        dwmapi
        imm32
        llama
        whisper
        winmm
        winhttp
        ole32
)