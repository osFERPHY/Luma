# Luma

**Luma** is a lightweight Windows desktop assistant built with **C++** and **Dear ImGui**, designed for running local large language models (LLMs) via **llama.cpp**.

![C++](https://img.shields.io/badge/C%2B%2B-98.9%25-00599C?logo=c%2B%2B&logoColor=white)
![CMake](https://img.shields.io/badge/CMake-1.1%25-064F8C?logo=cmake&logoColor=white)
![Platform](https://img.shields.io/badge/Platform-Windows-0078D6?logo=windows&logoColor=white)
![Version](https://img.shields.io/badge/Version-1.0.4-blueviolet)

---

## Features

- **Local LLM Inference** — Run AI models locally on your machine using `llama.cpp` with no external API dependencies.
- **Minimalist Desktop UI** — Fast, responsive graphical interface powered by **Dear ImGui**.
- **Built-in Tools** — Extensible utility module (`tools/` & `tools.h`) for desktop assistant workflows.
- **Clean Architecture** — Modular CMake project structure ready for expansion.

---

## Project Structure

```text
Luma/
├── asses/             # Application assets (icons, fonts, media)
├── deps/              # External dependencies (e.g., llama.cpp)
├── imgui/             # Dear ImGui submodule
├── src/               # Main application source code
├── tools/             # Assistant tools & utilities
├── CMakeLists.txt     # CMake build configuration
├── tools.h            # Shared tools header
├── .gitmodules        # Git submodules configuration
└── .gitignore         # Ignored build artifacts

![Luma Preview](assets/lumascreen.png)
![Luma Preview](assets/set1.png)
![Luma Preview](assets/set2.png)
![Luma Preview](assets/set3.png)
![Luma Preview](assets/set4.png)
![Luma Preview](assets/set5.png)
![Luma Preview](assets/set6.png)



git clone --recursive [https://github.com/osFERPHY/Luma.git](https://github.com/osFERPHY/Luma.git)
cd Luma

git submodule update --init --recursive



