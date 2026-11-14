#include "llm/local_model.h"
#include "llama.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

namespace
{
    constexpr int kContextSize  = 4096;
    constexpr int kMaxNewTokens = 1024;
    constexpr int kPromptChunk  = 512;

    // Довжина префікса, який не обривається посеред багатобайтового UTF-8 символу.
    // Потрібно, бо токен може містити лише частину літери (кирилиця = 2 байти).
    size_t Utf8CompleteLength(const std::string& s)
    {
        const size_t n = s.size();
        size_t i = n;
        int back = 0;
        while (i > 0 && back < 4)
        {
            const unsigned char c = static_cast<unsigned char>(s[i - 1]);
            if ((c & 0xC0) == 0x80) { --i; ++back; continue; }

            const size_t need = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
            const size_t have = n - (i - 1);
            return have >= need ? n : (i - 1);
        }
        return n;
    }
}

struct LocalModel::Impl
{
    llama_model*       model   = nullptr;
    const llama_vocab* vocab   = nullptr;
    llama_context*     ctx     = nullptr;
    llama_sampler*     sampler = nullptr;

    std::string chatTemplate;
    bool        disableThinking = false;

    std::atomic<bool> loaded{false};
    std::atomic<bool> busy{false};
    std::atomic<bool> cancel{false};
    std::thread       worker;

    std::string BuildPrompt(const std::vector<Message>& history) const
    {
        std::vector<llama_chat_message> msgs;
        msgs.reserve(history.size());
        for (const Message& m : history)
            msgs.push_back({ m.role.c_str(), m.content.c_str() });

        const char* tmpl = chatTemplate.empty() ? "chatml" : chatTemplate.c_str();

        std::vector<char> buf(8192);
        int n = llama_chat_apply_template(tmpl, msgs.data(), msgs.size(), true,
                                          buf.data(), static_cast<int32_t>(buf.size()));
        if (n > static_cast<int>(buf.size()))
        {
            buf.resize(n);
            n = llama_chat_apply_template(tmpl, msgs.data(), msgs.size(), true,
                                          buf.data(), static_cast<int32_t>(buf.size()));
        }
        if (n < 0) return {};

        std::string prompt(buf.data(), static_cast<size_t>(n));

        // Режим без «роздумів» для Qwen3 (еквівалент enable_thinking=false).
        // Надійніше за /no_think: модель одразу починає відповідь.
        if (disableThinking)
            prompt += "<think>\n\n</think>\n\n";

        return prompt;
    }

    std::vector<llama_token> Tokenize(const std::string& text) const
    {
        const int32_t len = static_cast<int32_t>(text.size());
        const int n = -llama_tokenize(vocab, text.c_str(), len, nullptr, 0, false, true);
        if (n <= 0) return {};

        std::vector<llama_token> tokens(static_cast<size_t>(n));
        if (llama_tokenize(vocab, text.c_str(), len, tokens.data(), n, false, true) < 0)
            return {};
        return tokens;
    }

    bool Run(std::vector<Message> history,
             const std::function<void(const std::string&)>& onToken,
             std::string& error)
    {
        // 1. Формуємо промпт; якщо не влазить у контекст — відкидаємо найстаріші повідомлення
        //    (system-повідомлення на початку лишається).
        std::vector<llama_token> tokens;
        for (;;)
        {
            const std::string prompt = BuildPrompt(history);
            tokens = Tokenize(prompt);
            if (tokens.empty())
            {
                error = "Tokenization failed.";
                return false;
            }
            if (static_cast<int>(tokens.size()) + kMaxNewTokens <= kContextSize)
                break;

            const size_t first = (!history.empty() && history[0].role == "system") ? 1 : 0;
            if (history.size() <= first + 1)
            {
                error = "Message is too long for the context window.";
                return false;
            }
            history.erase(history.begin() + first);
            if (first < history.size() && history[first].role == "assistant")
                history.erase(history.begin() + first);
        }

        // 2. Чистимо пам'ять і обробляємо промпт шматками.
        llama_memory_clear(llama_get_memory(ctx), true);
        llama_sampler_reset(sampler);

        for (size_t i = 0; i < tokens.size(); i += kPromptChunk)
        {
            if (cancel) return true;
            const int n = static_cast<int>(std::min<size_t>(kPromptChunk, tokens.size() - i));
            llama_batch batch = llama_batch_get_one(tokens.data() + i, n);
            if (llama_decode(ctx, batch) != 0)
            {
                error = "llama_decode failed while processing the prompt.";
                return false;
            }
        }

        // 3. Генерація зі стрімінгом.
        std::string pending;
        for (int i = 0; i < kMaxNewTokens && !cancel; ++i)
        {
            llama_token tok = llama_sampler_sample(sampler, ctx, -1);
            if (llama_vocab_is_eog(vocab, tok)) break;

            char piece[256];
            const int n = llama_token_to_piece(vocab, tok, piece, sizeof(piece), 0, false);
            if (n > 0)
            {
                pending.append(piece, static_cast<size_t>(n));
                const size_t ready = Utf8CompleteLength(pending);
                if (ready > 0)
                {
                    onToken(pending.substr(0, ready));
                    pending.erase(0, ready);
                }
            }

            llama_batch next = llama_batch_get_one(&tok, 1);
            if (llama_decode(ctx, next) != 0)
            {
                error = "llama_decode failed during generation.";
                return false;
            }
        }
        return true;
    }
};

LocalModel::LocalModel() : m_impl(new Impl())
{
    llama_backend_init();
}

LocalModel::~LocalModel()
{
    m_impl->cancel = true;
    if (m_impl->worker.joinable()) m_impl->worker.join();

    if (m_impl->sampler) llama_sampler_free(m_impl->sampler);
    if (m_impl->ctx)     llama_free(m_impl->ctx);
    if (m_impl->model)   llama_model_free(m_impl->model);

    llama_backend_free();
    delete m_impl;
}

bool LocalModel::IsLoaded() const
{
    return m_impl->loaded;
}

bool LocalModel::Load(const std::string& modelPath)
{
    if (m_impl->loaded) return true;

    llama_model_params mp = llama_model_default_params();
    mp.n_gpu_layers = 99;

    m_impl->model = llama_model_load_from_file(modelPath.c_str(), mp);
    if (!m_impl->model) return false;

    m_impl->vocab = llama_model_get_vocab(m_impl->model);

    if (const char* tmpl = llama_model_chat_template(m_impl->model, nullptr))
    {
        m_impl->chatTemplate = tmpl;
        m_impl->disableThinking = m_impl->chatTemplate.find("enable_thinking") != std::string::npos;
    }

    const unsigned hw = std::thread::hardware_concurrency();
    const int threads = static_cast<int>(std::max(1u, hw / 2));

    llama_context_params cp = llama_context_default_params();
    cp.n_ctx           = kContextSize;
    cp.n_batch         = kPromptChunk;
    cp.n_ubatch        = kPromptChunk;
    cp.n_threads       = threads;
    cp.n_threads_batch = threads;

    m_impl->ctx = llama_init_from_model(m_impl->model, cp);
    if (!m_impl->ctx)
    {
        llama_model_free(m_impl->model);
        m_impl->model = nullptr;
        return false;
    }

    // Рекомендовані Qwen3 параметри для режиму без thinking.
    m_impl->sampler = llama_sampler_chain_init(llama_sampler_chain_default_params());
    llama_sampler_chain_add(m_impl->sampler, llama_sampler_init_top_k(20));
    llama_sampler_chain_add(m_impl->sampler, llama_sampler_init_top_p(0.8f, 1));
    llama_sampler_chain_add(m_impl->sampler, llama_sampler_init_temp(0.7f));
    llama_sampler_chain_add(m_impl->sampler, llama_sampler_init_dist(LLAMA_DEFAULT_SEED));

    m_impl->loaded = true;
    return true;
}

bool LocalModel::GenerateAsync(const std::vector<Message>& history,
                               std::function<void(const std::string&)> onToken,
                               std::function<void(bool, const std::string&)> onDone)
{
    if (!m_impl->loaded) return false;
    if (m_impl->busy.exchange(true)) return false;

    m_impl->cancel = false;
    if (m_impl->worker.joinable()) m_impl->worker.join();

    m_impl->worker = std::thread([this, history, onToken, onDone]()
    {
        std::string error;
        bool ok = false;
        try
        {
            ok = m_impl->Run(history, onToken, error);
        }
        catch (const std::exception& e)
        {
            error = e.what();
        }

        m_impl->busy = false;
        if (onDone) onDone(ok, error);
    });
    return true;
}

void LocalModel::Cancel()
{
    m_impl->cancel = true;
}