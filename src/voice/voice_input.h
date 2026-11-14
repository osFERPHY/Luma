#pragma once
#include <functional>
#include <string>
#include <vector>

// Голосовий ввід: запис з мікрофона (waveIn) -> сегментація по тиші -> Whisper.
//
// Потоки:
//   * capture-потік  — читає мікрофон, ріже мову на фрази, пише WAV, ставить у чергу;
//   * worker-потік   — по черзі розпізнає WAV через whisper.cpp і викликає OnTranscript.
// Колбеки викликаються НЕ з UI-потоку: не чіпайте з них UI-стан напряму.
class VoiceInput {
public:
    static VoiceInput& Get();
    ~VoiceInput();

    void StartListening();
    void StopListening();      // блокує до завершення capture-потоку (~100 мс)
    void Shutdown();           // зупиняє все й звільняє Whisper (безпечно викликати кілька разів)

    bool IsListening() const;
    bool IsProcessing() const; // true, поки є фрази в черзі або йде розпізнавання
    int  GetMicVolume() const;

    // Чутливість мікрофона: поріг гучності (RMS), вище якого починається запис фрази.
    // Менше значення = чутливіший мікрофон. Діє одразу, навіть під час запису.
    void SetSpeechThreshold(int rms);
    int  GetSpeechThreshold() const;

    // Вибір пристрою запису за назвою ("" = системний за замовчуванням).
    // Якщо запис іде — перезапускається на новому пристрої.
    // Назви waveIn обрізаються Windows до 31 символу.
    void SetInputDevice(const std::string& name);
    std::string GetInputDevice() const;
    static std::vector<std::string> ListInputDevices();

    // true один раз, якщо мікрофон не вдалося відкрити / запис впав сам.
    bool ConsumeStartFailure();

    // Шлях до ggml-*.bin. Після виклику модель одразу прогрівається у фоні.
    void SetModelPath(const std::string& path);

    // text — розпізнаний текст (може бути порожнім), error — не порожній при помилці.
    void SetOnTranscript(std::function<void(const std::string& text, const std::string& error)> callback);
    void SetDebugCallback(std::function<void(const std::string& msg)> callback);

private:
    VoiceInput() = default;
};

// Синхронне розпізнавання одного WAV (16 kHz, mono, PCM16). Повертає текст або рядок, що починається з "ERROR:".
std::string TranscribeAudioLocal(const std::string& wavPath, const std::string& modelPath);