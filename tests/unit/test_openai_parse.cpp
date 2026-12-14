// Unit tests for the remote OpenAI-compatible client helpers
// (src/openai_client.h + the config.h model-id predicate).
//
// Everything here is pure — no sockets, no server. The hard parts of the
// remote backend are URL handling and response-shape parsing, and a parser
// you cannot run in a test is a parser nobody checks (same rationale as
// test_kiwix_parse.cpp).
//
// Build:  make -C tests/unit test_openai_parse && tests/unit/test_openai_parse

#include <cassert>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "openai_client.h"
#include "config.h"

static int failures = 0;

static void check(bool ok, const std::string& what, const std::string& got = "") {
    if (ok) { std::cout << "  ok   " << what << "\n"; return; }
    std::cout << "  FAIL " << what << (got.empty() ? "" : "  got: [" + got + "]") << "\n";
    failures++;
}

int main() {
    std::cout << "test_openai_parse" << std::endl;

    // ── detail::split_url ───────────────────────────────────────────
    {
        std::string scheme, host, prefix;
        int port = 0;

        check(remote_api::detail::split_url("http://hub:5002/api/inference",
                                             scheme, host, port, prefix)
              && scheme == "http" && host == "hub" && port == 5002
              && prefix == "/api/inference",
              "host:port/path", host + ":" + std::to_string(port) + prefix);

        check(remote_api::detail::split_url("http://hub", scheme, host, port, prefix)
              && scheme == "http" && host == "hub" && port == 80 && prefix.empty(),
              "default port 80, empty prefix");

        check(remote_api::detail::split_url("https://hub", scheme, host, port, prefix)
              && scheme == "https" && port == 443,
              "https default port 443");

        check(remote_api::detail::split_url("HTTP://HUB:8080/", scheme, host, port, prefix)
              && scheme == "http" && host == "HUB" && port == 8080 && prefix == "/",
              "scheme lowercased, trailing slash kept as prefix");

        check(remote_api::detail::split_url("http://[::1]:8080/v1", scheme, host, port, prefix)
              && host == "[::1]" && port == 8080 && prefix == "/v1",
              "bracketed IPv6 literal");

        check(remote_api::detail::split_url("http://user:pass@hub:5002/x", scheme, host, port, prefix)
              && host == "hub" && port == 5002 && prefix == "/x",
              "userinfo stripped");

        check(!remote_api::detail::split_url("hub:5002/v1", scheme, host, port, prefix),
              "no scheme → rejected");
        check(!remote_api::detail::split_url("ftp://hub", scheme, host, port, prefix),
              "non-HTTP scheme → rejected");
        check(!remote_api::detail::split_url("http://hub:notaport/", scheme, host, port, prefix),
              "non-numeric port → rejected");
        check(!remote_api::detail::split_url("http://", scheme, host, port, prefix),
              "empty host → rejected");
    }

    // ── endpoint_url ─────────────────────────────────────────────────
    {
        // The documented contract: the base is the ROOT; JIC appends the
        // OpenAI route itself.
        check(remote_api::endpoint_url("http://hub:5002/api/inference",
                                        "/v1/chat/completions")
              == "http://hub:5002/api/inference/v1/chat/completions",
              "root base + chat route");
        check(remote_api::endpoint_url("http://hub:5002/api/inference/",
                                        "/v1/embeddings")
              == "http://hub:5002/api/inference/v1/embeddings",
              "trailing slash tolerated");
        // Tolerated shape: a base that already ends in /v1 must not double it.
        check(remote_api::endpoint_url("http://hub:5002/v1",
                                        "/v1/chat/completions")
              == "http://hub:5002/v1/chat/completions",
              "base already ending /v1");
        check(remote_api::endpoint_url("", "/v1/embeddings").empty(),
              "empty base stays empty");
    }

    // ── parse_chat_content ───────────────────────────────────────────
    {
        const std::string good = R"({"id":"x","object":"chat.completion",
            "choices":[{"index":0,"message":{"role":"assistant",
            "content":"hello"},"finish_reason":"stop"}]})";
        check(remote_api::parse_chat_content(good) == "hello",
              "choices[0].message.content");

        check(remote_api::parse_chat_content(
                  R"({"choices":[{"message":{"content":""}}]})").empty(),
              "empty content → empty string");
        check(remote_api::parse_chat_content(R"({"error":{"message":"nope"}})").empty(),
              "error body → empty, never throws");
        check(remote_api::parse_chat_content("not json at all").empty(),
              "garbage → empty");
        check(remote_api::parse_chat_content("").empty(),
              "empty body → empty");
        check(remote_api::parse_chat_content(R"({"choices":[]})").empty(),
              "no choices → empty");
    }

    // ── parse_embedding ──────────────────────────────────────────────
    {
        const std::string good = R"({"object":"list","data":[
            {"object":"embedding","index":0,"embedding":[0.5,-1.0,2.0]}]})";
        auto v = remote_api::parse_embedding(good);
        check(v.size() == 3 && v[0] == 0.5f && v[1] == -1.0f && v[2] == 2.0f,
              "data[0].embedding", std::to_string(v.size()));

        check(remote_api::parse_embedding(R"({"data":[{"embedding":"nope"}]})").empty(),
              "non-numeric embedding → empty");
        check(remote_api::parse_embedding(R"({"data":[]})").empty(),
              "empty data → empty");
        check(remote_api::parse_embedding("garbage").empty(),
              "garbage → empty");
    }

    // ── looks_like_model_id (config.h) ──────────────────────────────
    {
        check(looks_like_model_id("nomic-embed-text"), "dashed id");
        check(looks_like_model_id("gemma4:e4b"), "tagged id");
        check(looks_like_model_id("Qwen/Qwen2-7B"), "org/model id");
        check(looks_like_model_id("model.v1_2"), "dots and underscores");
        check(!looks_like_model_id(""), "empty is not an id");
        check(!looks_like_model_id("Gemini Embedding 2"), "display name with spaces");
        check(!looks_like_model_id("my model, really"), "commas");
    }

    // ── get_embedding_api_model fallback chain (config.h) ───────────
    {
        // The env is process-global; save/restore around each case.
        auto set_env = [](const char* k, const char* v) {
            if (v) ::setenv(k, v, 1); else ::unsetenv(k);
        };

        set_env("JIC_EMBEDDING_API_MODEL", nullptr);
        set_env("EMBEDDING_MODEL", nullptr);
        // No display name env → the default EMBEDDING_MODEL ("gemini-embedding-2")
        // is itself id-shaped, so it is used as the id.
        check(get_embedding_api_model() == "gemini-embedding-2",
              "fallback to id-shaped display default", get_embedding_api_model());

        set_env("EMBEDDING_MODEL", "Some Friendly Name");
        check(get_embedding_api_model() == "nomic-embed-text",
              "display name that is not an id → sane default", get_embedding_api_model());

        set_env("JIC_EMBEDDING_API_MODEL", "explicit-id");
        check(get_embedding_api_model() == "explicit-id",
              "explicit JIC_EMBEDDING_API_MODEL wins");

        set_env("JIC_EMBEDDING_API_MODEL", nullptr);
        set_env("EMBEDDING_MODEL", nullptr);
    }

    std::cout << (failures ? "\nFAILED: " + std::to_string(failures) + "\n" : "\nall passed\n");
    return failures ? 1 : 0;
}
