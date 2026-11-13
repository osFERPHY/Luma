#pragma once

#include <functional>
#include <string>
#include <vector>

// Одне повідомлення розмови. role: "system" | "user" | "assistant"
struct Message
{
    std::string role;
    std::string content;
};

class LocalModel
{
public:
    LocalModel();
    ~LocalModel();

    LocalModel(const LocalModel&) = delete;
    LocalModel& operator=(const LocalModel&) = delete;

    // Блокуюча функція: викликай з окремого потоку, щоб не вішати вікно.
    bool Load(const std::string& modelPath);
    bool IsLoaded() const;

    // Запускає генерацію в окремому потоці.
    // onToken викликається для кожного готового шматка тексту (завжди повний UTF-8).
    // onDone(ok, error) викликається один раз наприкінці (також після Cancel()).
    // Повертає false, якщо модель не завантажена або вже щось генерує.
    // Колбеки викликаються з ІНШОГО потоку.
    bool GenerateAsync(const std::vector<Message>& history,
                       std::function<void(const std::string&)> onToken,
                       std::function<void(bool ok, const std::string& error)> onDone);

    // Переривання поточної генерації (безпечно викликати з будь-якого потоку).
    void Cancel();

private:
    struct Impl;
    Impl* m_impl;
};