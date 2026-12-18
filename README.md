# Luma

**Luma** is a lightweight Windows desktop assistant built with **C++** and **Dear ImGui**, designed for running local large language models (LLMs) via **llama.cpp**.

![C++](https://img.shields.io/badge/C%2B%2B-98.9%25-00599C?logo=c%2B%2B&logoColor=white)
![CMake](https://img.shields.io/badge/CMake-1.1%25-064F8C?logo=cmake&logoColor=white)
![Platform](https://img.shields.io/badge/Platform-Windows-0078D6?logo=windows&logoColor=white)
![Version](https://img.shields.io/badge/Version-1.0.4-blueviolet)

---

## Screenshots

![Luma Preview](assets/lumascreen.png)
![Luma Settings 1](assets/set1.png)
![Luma Settings 2](assets/set2.png)
![Luma Settings 3](assets/set3.png)
![Luma Settings 4](assets/set4.png)
![Luma Settings 5](assets/set5.png)
![Luma Settings 6](assets/set6.png)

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
├── assets/            # Application assets (icons, fonts, media)
├── deps/              # External dependencies (e.g., llama.cpp)
├── imgui/             # Dear ImGui submodule
├── src/               # Main application source code
├── tools/             # Assistant tools & utilities
├── CMakeLists.txt     # CMake build configuration
├── tools.h            # Shared tools header
├── .gitmodules        # Git submodules configuration
└── .gitignore         # Ignored build artifacts
```

---

## Getting Started

### Prerequisites

- **Windows 10 / 11**
- **CMake** (3.16+)
- **C++20 compatible compiler** (MSVC / Visual Studio or MinGW)
- **Git**

### Clone & Build

```bash
git clone --recursive https://github.com/osFERPHY/Luma.git
cd Luma
```

If you already cloned the repository without submodules:

```bash
git submodule update --init --recursive
```

Build with CMake:

```bash
mkdir build
cd build
cmake ..
cmake --build . --config Release
```

---

## Tech Stack

- **Language:** C++ (C++20)
- **UI:** Dear ImGui
- **LLM Backend:** llama.cpp
- **Build System:** CMake

---

## Author

**osFERPHY (Ferphy)**