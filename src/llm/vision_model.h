#pragma once

#include <atomic>
#include <string>
#include <vector>

// Called on Luma's worker thread; no Ollama or network service is used.
namespace VisionModel {
std::string AnalyzePng(const std::vector<unsigned char>& png, int width, int height,
                       const std::string& question, const std::atomic<bool>& cancelled);
}
