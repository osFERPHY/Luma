cmake_minimum_required(VERSION 3.20)

project(Luma LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Вирішуємо помилку з char8_t в C++20 для MSVC (потрібно для llama.cpp)
if(MSVC)
    add_compile_options(/utf-8 /Zc:char8_t-)
endif()

# ==========================================
# Налаштування llama.cpp
# ==========================================
set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_SERVER OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

add_subdirectory(deps/llama.cpp)

# ==========================================
# Налаштування whisper.cpp
# ==========================================
set(WHISPER_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(WHISPER_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)

add_subdirectory(deps/whisper.cpp)

# ==========================================
# Налаштування ImGui
# ==========================================
set(IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/imgui")

# ==========================================
# Збірка Luma
# ==========================================
add_executable(Luma WIN32
        src/main.cpp
        src/ui/luma_ui.cpp
        src/ai/local_model.cpp
        src/ai/tools.cpp
        src/core/app_state.h
        src/ai/groq_provider.cpp
        src/ai/gemini_provider.cpp
        src/voice/voice_input.cpp
        src/voice/tts.cpp

        ${IMGUI_DIR}/imgui.cpp
        ${IMGUI_DIR}/imgui_draw.cpp
        ${IMGUI_DIR}/imgui_tables.cpp
        ${IMGUI_DIR}/imgui_widgets.cpp

        ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
        ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
)

target_include_directories(Luma PRIVATE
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