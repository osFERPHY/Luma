#pragma once

#include <functional>
#include <string>
#include <vector>
#include "llm/local_model.h" // Для struct Message

class GeminiProvider
{
public:
    GeminiProvider();
    ~GeminiProvider();

    GeminiProvider(const GeminiProvider&) = delete;
    GeminiProvider& operator=(const GeminiProvider&) = delete;

    // Перевіряє, чи є ключ. Сама ініціалізація відбувається при запиті.
    bool Load(const std::string& apiKey);
    bool IsLoaded() const;

    bool GenerateAsync(const std::vector<Message>& history,
                       std::function<void(const std::string&)> onToken,
                       std::function<void(bool, const std::string&)> onDone);

    void Cancel();

private:
    struct Impl;
    Impl* m_impl;
};