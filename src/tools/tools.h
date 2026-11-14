#pragma once

#include <atomic>
#include <map>
#include <string>
#include <vector>

enum class ToolMode : int { Off = 0, Ask = 1, Allow = 2 };

struct ToolCall { std::string name; std::map<std::string, std::string> args; };
struct ToolInfo { const char* name; const char* argsHint; const char* description; ToolMode defaultMode; };

struct ActionSettings
{
    bool                            enabled = true;
    std::string                     geminiApiKey = "";
    std::string                     groqApiKey = ""; // <-- ДОДАНО
    std::map<std::string, ToolMode> modes;

    ToolMode Get(const std::string& name) const;
};

namespace Tools
{
    const std::vector<ToolInfo>& All();
    const ToolInfo*              Find(const std::string& name);
    ActionSettings&              Settings();
    void                         LoadSettings();
    void                         SaveSettings();
    std::string                  DataDir();
    bool                         ParseCall(const std::string& modelOutput, ToolCall& out);
    std::string                  Describe(const ToolCall& call);
    std::string                  Execute(const ToolCall& call);
    // Background tools; vision runs in-process and the key argument is unused.
    std::string                  OpenAnyYouTubeVideo(const std::atomic<bool>& cancelled);
    std::string                  SearchAndOpenYouTubeVideo(const ToolCall& call, const std::atomic<bool>& cancelled);
    std::string                  ControlMediaSession(const ToolCall& call, const std::atomic<bool>& cancelled);
    std::string                  InspectUI(const std::atomic<bool>& cancelled);
    std::string                  InspectScreen(const ToolCall& call, const std::string& geminiKey, const std::atomic<bool>& cancelled);
    std::vector<std::string>     PollFinishedTimers();
}