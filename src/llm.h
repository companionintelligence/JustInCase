#pragma once

#include <string>
#include <vector>
#include <mutex>
#include <iostream>
#include <cstring>
#include <algorithm>
#include "llama.h"
#include "config.h"
#include "openai_client.h"

class LLMGenerator {
private:
    llama_model*   model = nullptr;
    llama_context* ctx   = nullptr;
    std::mutex     mutex;
    // Set by init() when JIC_LLM_API_BASE is configured: generate() then
    // talks to the remote OpenAI-compatible backend and no GGUF is ever
    // loaded. Chosen once at init(); the env is not re-read per request.
    bool remote_ = false;

    // The system message, picked by whether the prompt carries retrieved
    // reference material. Shared by the local and remote generate paths so
    // they cannot drift apart.
    static const char* system_prompt_for(const std::string& prompt) {
        if (prompt.find("REFERENCE MATERIALS:") != std::string::npos) {
            return "You are a knowledgeable emergency-preparedness assistant. "
                   "Answer clearly and practically using the reference materials "
                   "provided.  Cite the source document when possible.  If the "
                   "references don't cover the question, say so honestly.";
        }
        return "You are a helpful AI assistant.  Be friendly, concise, "
               "and informative.";
    }

    // POST {base}/v1/chat/completions, non-streaming. Same posture as the
    // local path's error strings: an "Error: ..." string the UI renders,
    // never an exception across the handler boundary.
    std::string remote_generate(const std::string& prompt) {
        nlohmann::json body;
        body["model"]       = get_llm_api_model();
        body["temperature"] = 0.7f;   // same as the local sampler's temp
        body["max_tokens"]  = LLM_MAX_TOKENS;
        body["stream"]      = false;
        body["messages"] = nlohmann::json::array({
            {{"role", "system"}, {"content", system_prompt_for(prompt)}},
            {{"role", "user"},   {"content", prompt}},
        });

        const std::string url = remote_api::endpoint_url(
                get_llm_api_base(), "/v1/chat/completions");
        const auto res = remote_api::post_json(
                url, get_llm_api_key(), body.dump(),
                LLM_API_READ_TIMEOUT_SECONDS);

        if (!res.ok) {
            std::cerr << "LLM: remote chat request failed: " << res.error
                      << std::endl;
            return "Error: remote chat backend unavailable (" + res.error + ")";
        }

        const std::string content = remote_api::parse_chat_content(res.body);
        if (content.empty()) {
            std::cerr << "LLM: remote chat response carried no content"
                      << std::endl;
            return "I'm having trouble generating a response. Please try again.";
        }

        std::cout << "LLM: remote generated " << content.length()
                  << " chars" << std::endl;
        return content;
    }

public:
    ~LLMGenerator() {
        if (ctx)   llama_free(ctx);
        if (model) llama_model_free(model);
    }

    bool init() {
        // Remote OpenAI-compatible backend: nothing to load, nothing to
        // free — generate() below takes the HTTP path instead. The startup
        // log ("chat backend: remote ...") is emitted by main(); this is
        // the entire local-bypass.
        if (remote_chat_enabled()) {
            remote_ = true;
            return true;
        }

        // Idempotent: the background loader retries this until it succeeds,
        // so free any partially-initialised state from a prior failed attempt
        // before reloading — otherwise a reload would leak a model/context.
        if (ctx)   { llama_free(ctx);         ctx   = nullptr; }
        if (model) { llama_model_free(model); model = nullptr; }

        llama_model_params model_params = llama_model_default_params();
        // GPU offload. 0 (the default) is pure CPU and is what a default image
        // can do at all: the shipped build links only the CPU backend, so
        // asking for layers there is silently ignored by llama.cpp rather than
        // failing — which is why the number is echoed in the log below and
        // reported on /status, instead of being trusted.
        model_params.n_gpu_layers = env_or_int("JIC_N_GPU_LAYERS", 0);
        if (model_params.n_gpu_layers > 0)
            std::cout << "LLM: requesting " << model_params.n_gpu_layers
                      << " GPU layer(s)" << std::endl;
        model = llama_model_load_from_file(get_llm_model_path().c_str(), model_params);
        if (!model) {
            std::cerr << "Failed to load LLM model from "
                      << get_llm_model_path() << std::endl;
            return false;
        }

        llama_context_params ctx_params = llama_context_default_params();
        ctx_params.n_ctx          = LLM_CONTEXT_SIZE;
        ctx_params.n_batch        = LLM_BATCH_SIZE;
        ctx_params.n_ubatch       = LLM_BATCH_SIZE;
        ctx_params.n_threads      = 4;
        ctx_params.n_threads_batch = 4;

        ctx = llama_init_from_model(model, ctx_params);
        if (!ctx) {
            std::cerr << "Failed to create LLM context" << std::endl;
            return false;
        }
        return true;
    }

    std::string generate(const std::string& prompt) {
        std::lock_guard<std::mutex> lock(mutex);

        if (remote_) return remote_generate(prompt);

        std::cout << "LLM: starting generation" << std::endl;

        // Fresh context for each request
        llama_free(ctx);
        llama_context_params ctx_params = llama_context_default_params();
        ctx_params.n_ctx          = LLM_CONTEXT_SIZE;
        ctx_params.n_batch        = LLM_BATCH_SIZE;
        ctx_params.n_ubatch       = LLM_BATCH_SIZE;
        ctx_params.n_threads      = 4;
        ctx_params.n_threads_batch = 4;
        ctx = llama_init_from_model(model, ctx_params);

        if (!ctx) {
            std::cerr << "LLM: failed to recreate context" << std::endl;
            return "Error: failed to recreate LLM context";
        }

        // ── Vocab & chat template ────────────────────────────────────
        const llama_vocab* vocab = llama_model_get_vocab(model);
        const char* tmpl = llama_model_chat_template(model, nullptr);

        // Build chat messages
        std::vector<llama_chat_message> messages;

        llama_chat_message sys_msg = {"system", system_prompt_for(prompt)};
        messages.push_back(sys_msg);

        llama_chat_message user_msg = {"user", prompt.c_str()};
        messages.push_back(user_msg);

        // Apply chat template
        std::vector<char> formatted(4096);
        int flen = llama_chat_apply_template(
                tmpl, messages.data(), messages.size(),
                true, formatted.data(), formatted.size());
        if (flen > static_cast<int>(formatted.size())) {
            formatted.resize(flen);
            flen = llama_chat_apply_template(
                    tmpl, messages.data(), messages.size(),
                    true, formatted.data(), formatted.size());
        }
        if (flen < 0)
            return "Error: failed to apply chat template";

        std::string formatted_prompt(formatted.begin(), formatted.begin() + flen);

        // ── Tokenize ─────────────────────────────────────────────────
        int n_prompt = -llama_tokenize(
                vocab, formatted_prompt.c_str(), formatted_prompt.size(),
                NULL, 0, true, true);
        if (n_prompt <= 0) return "Error: invalid prompt token count";

        std::vector<llama_token> prompt_tokens(n_prompt);
        int actual = llama_tokenize(
                vocab, formatted_prompt.c_str(), formatted_prompt.size(),
                prompt_tokens.data(), prompt_tokens.size(), true, true);
        if (actual < 0) return "Error: tokenization failed";
        prompt_tokens.resize(actual);

        std::cout << "LLM: " << actual << " prompt tokens" << std::endl;

        // Truncate if necessary, leaving room for the response
        int n_ctx = llama_n_ctx(ctx);
        int max_prompt = n_ctx - LLM_MAX_TOKENS;
        if (max_prompt < 256) max_prompt = 256;
        if (static_cast<int>(prompt_tokens.size()) > max_prompt) {
            std::cerr << "LLM: truncating prompt from "
                      << prompt_tokens.size() << " to " << max_prompt << std::endl;
            prompt_tokens.resize(max_prompt);
        }

        // ── Evaluate prompt ──────────────────────────────────────────
        // Feed the prompt in n_batch-sized slices: passing more tokens
        // than n_batch to llama_decode trips a GGML_ASSERT and aborts
        // the whole process (any RAG prompt with retrieved context is
        // longer than one batch).
        for (int i = 0; i < static_cast<int>(prompt_tokens.size());
             i += LLM_BATCH_SIZE) {
            int n_eval = std::min(LLM_BATCH_SIZE,
                                  static_cast<int>(prompt_tokens.size()) - i);
            llama_batch batch = llama_batch_get_one(
                    prompt_tokens.data() + i, n_eval);
            if (llama_decode(ctx, batch) != 0)
                return "Error: failed to process prompt";
        }

        // ── Sample tokens ────────────────────────────────────────────
        llama_sampler* smpl = llama_sampler_chain_init(
                llama_sampler_chain_default_params());
        llama_sampler_chain_add(smpl, llama_sampler_init_min_p(0.05f, 1));
        llama_sampler_chain_add(smpl, llama_sampler_init_temp(0.7f));
        llama_sampler_chain_add(smpl, llama_sampler_init_dist(LLAMA_DEFAULT_SEED));

        std::string response;
        int n_decode = 0;

        try {
            while (n_decode < LLM_MAX_TOKENS) {
                llama_token tok = llama_sampler_sample(smpl, ctx, -1);

                if (llama_vocab_is_eog(vocab, tok)) break;

                char buf[256];
                int n = llama_token_to_piece(vocab, tok, buf, sizeof(buf), 0, true);
                if (n < 0) break;
                response.append(buf, n);

                llama_batch batch = llama_batch_get_one(&tok, 1);
                if (static_cast<int>(prompt_tokens.size()) + n_decode + 1 >= n_ctx)
                    break;
                if (llama_decode(ctx, batch) != 0) break;

                n_decode++;
            }
        } catch (const std::exception& e) {
            std::cerr << "LLM: exception during generation: "
                      << e.what() << std::endl;
            response = "Error occurred during response generation.";
        }

        llama_sampler_free(smpl);

        if (response.empty())
            return "I'm having trouble generating a response. Please try again.";

        std::cout << "LLM: generated " << response.length()
                  << " chars (" << n_decode << " tokens)" << std::endl;
        return response;
    }
};
