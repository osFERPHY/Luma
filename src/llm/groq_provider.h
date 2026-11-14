#pragma once

#include <functional>
#include <string>
#include <vector>
#include "llm/local_model.h" // Для struct Message

class GroqProvider
{
public:
    GroqProvider();
    ~GroqProvider();

    GroqProvider(const GroqProvider&) = delete;
    GroqProvider& operator=(const GroqProvider&) = delete;

    bool Load(const std::string& apiKey);
    bool IsLoaded() const;
    bool IsWaitingForLimit() const;

    bool GenerateAsync(const std::vector<Message>& history,
                       std::function<void(const std::string&)> onToken,
                       std::function<void(bool, const std::string&)> onDone,
                       bool useSmallModel);

    void Cancel();

private:
    struct Impl;
    Impl* m_impl;
};