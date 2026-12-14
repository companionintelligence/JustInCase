#pragma once

// ── Remote OpenAI-compatible inference client ─────────────────────────
//
// Optional pooled-inference backend: when JIC_LLM_API_BASE /
// JIC_EMBEDDING_API_BASE are set, the chat LLM and/or the embedding model
// are served by a REMOTE OpenAI-compatible endpoint (e.g. the Companion
// Hub's /v1/chat/completions and /v1/embeddings) instead of a local GGUF.
// When neither is set, nothing here is ever called and the local llama.cpp
// path is untouched.
//
// WHY httplib::Client AND NOT A NEW DEPENDENCY.
//
// cpp-httplib is already a build dependency of this repo (src/server.cpp
// serves with it; src/kiwix_client.h is a client with it) and supports
// outgoing requests natively. Adding curl or anything else would be a new
// link-time dependency for two POSTs.
//
// TWO httplib GOTCHAS THIS FILE WORKS AROUND.
//
// 1. Client(scheme_host_port) parses ONLY scheme://host:port — a base URL
//    with a path prefix (http://host:5002/api/inference) does not match
//    its regex and would be silently treated as a bare hostname on port 80.
//    So split_url() below does the parsing, and the path prefix is
//    re-prepended to every request path.
// 2. https requires CPPHTTPLIB_OPENSSL_SUPPORT at compile time; the stock
//    build does not define it, and the Client constructor THROWS on an
//    https scheme. That is surfaced as a clear error string rather than an
//    exception escaping into a request handler.
//
// The parsing half (split_url, parse_chat_content, parse_embedding) is pure
// and unit-tested — see tests/unit/test_openai_parse.cpp. (The model-id
// shape predicate lives in src/config.h, next to the fallback chain that
// uses it.)

#include <cctype>
#include <string>
#include <vector>

#include "config.h"
#include "httplib.h"
#include "nlohmann/json.hpp"

namespace remote_api {

// Outcome of one POST. `ok` is true only for a 2xx response, in which case
// `body` holds it. On failure `error` is a short human-readable reason —
// deliberately WITHOUT the response body, which at that point could quote
// anything (including request echoes).
struct PostResult {
    bool        ok    = false;
    int         status = 0;   // HTTP status, or 0 when no response arrived
    std::string body;         // response body, only when ok
    std::string error;        // failure reason, only when !ok
};

namespace detail {

// "http://host[:port][/prefix]" → ("http", "host", port, "/prefix").
// An empty prefix comes back empty; a missing port defaults to 80 (http) or
// 443 (https). Returns false when the URL has no usable host — the caller
// must not guess at that.
inline bool split_url(const std::string& url, std::string& scheme,
                      std::string& host, int& port, std::string& prefix) {
    const auto sep = url.find("://");
    if (sep == std::string::npos) return false;
    scheme = url.substr(0, sep);
    for (auto& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (scheme != "http" && scheme != "https") return false;

    const auto rest = url.substr(sep + 3);
    const auto slash = rest.find('/');
    const std::string authority = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    prefix = (slash == std::string::npos) ? std::string() : rest.substr(slash);

    // Strip any userinfo (someone pasted user:pass@host) — the bearer token
    // belongs in the header, not the URL.
    const auto at = authority.rfind('@');
    const std::string hostport = (at == std::string::npos) ? authority : authority.substr(at + 1);

    // Port: a bracketed IPv6 literal ("[::1]:8080") has its colons INSIDE
    // the brackets — only a colon after the closing bracket is a port
    // separator. A bare "host:port" splits on its (single) colon.
    size_t colon = std::string::npos;
    if (!hostport.empty() && hostport.front() == '[') {
        const auto close = hostport.find(']');
        if (close != std::string::npos)
            colon = hostport.find(':', close);
    } else {
        colon = hostport.rfind(':');
    }
    if (colon != std::string::npos) {
        host = hostport.substr(0, colon);
        try {
            port = std::stoi(hostport.substr(colon + 1));
        } catch (...) {
            return false;
        }
    } else {
        host = hostport;
        port = (scheme == "https") ? 443 : 80;
    }
    return !host.empty() && port > 0 && port < 65536;
}

}  // namespace detail

// Model-id shape checking lives in src/config.h (looks_like_model_id),
// because the EMBEDDING_MODEL-fallback decision is made there.

// Base root URL + OpenAI route → full endpoint URL. The base is the ROOT
// (e.g. "http://host:5002/api/inference"); JIC appends the route
// ("/v1/chat/completions", "/v1/embeddings"). Tolerates a base that already
// ends in "/v1" (then only the route's remainder is appended) and trailing
// slashes. An empty base yields an empty string — callers check
// remote_*_enabled() first.
inline std::string endpoint_url(const std::string& base, const std::string& route) {
    std::string b = base;
    while (!b.empty() && b.back() == '/') b.pop_back();
    if (b.empty()) return b;
    const std::string v1 = "/v1";
    if (b.size() >= v1.size() &&
        b.compare(b.size() - v1.size(), v1.size(), v1) == 0)
        return b + route.substr(3);   // route minus its leading "/v1"
    return b + route;
}

// choices[0].message.content from a /v1/chat/completions response, or ""
// when the body is missing, malformed, or carries no content. Never throws.
inline std::string parse_chat_content(const std::string& body) {
    try {
        auto j = nlohmann::json::parse(body);
        auto& c = j["choices"][0]["message"]["content"];
        return (c.is_string()) ? c.get<std::string>() : std::string();
    } catch (const std::exception&) {
        return std::string();
    }
}

// data[0].embedding from a /v1/embeddings response, or {} when malformed.
// Never throws. Callers additionally check the vector length against
// EMBEDDING_DIM — parse success says nothing about dimension.
inline std::vector<float> parse_embedding(const std::string& body) {
    try {
        auto j = nlohmann::json::parse(body);
        std::vector<float> out;
        for (auto& v : j["data"][0]["embedding"]) {
            if (!v.is_number()) return {};
            out.push_back(v.get<float>());
        }
        return out;
    } catch (const std::exception&) {
        return {};
    }
}

// POST `body` (JSON) to `url`; on a 2xx, returns it in PostResult::body.
// ONE retry on a connection error or 5xx — a 4xx is the caller's fault and
// is not retried. Timeouts: connect is LLM_API_CONNECT_TIMEOUT_SECONDS for
// both uses; read is `read_timeout_sec` (the caller picks — a chat
// completion can legitimately take minutes, an embedding call should not).
inline PostResult post_json(const std::string& url, const std::string& api_key,
                            const std::string& body, int read_timeout_sec) {
    PostResult out;
    std::string scheme, host, prefix;
    int port = 0;
    if (!detail::split_url(url, scheme, host, port, prefix)) {
        out.error = "invalid API base URL '" + url + "'";
        return out;
    }

    // The stock build (see Dockerfile) links no TLS, and httplib's Client
    // constructor THROWS on an https scheme when CPPHTTPLIB_OPENSSL_SUPPORT
    // is undefined — an exception escaping a request handler would surface as
    // a bare 500. Refuse https here with a message an operator can act on;
    // remote pools on a private network are reached over http anyway (the
    // same posture as JIC_KIWIX_URL).
    if (scheme == "https") {
        out.error = "https API bases are not supported by this build — use an "
                    "http base (e.g. a reverse proxy or the pool's LAN address)";
        return out;
    }

    httplib::Headers headers;
    headers.emplace("Accept", "application/json");
    if (!api_key.empty())
        headers.emplace("Authorization", "Bearer " + api_key);

    // split_url() put EVERYTHING after host:port — including the OpenAI
    // route — into `prefix`, so that is the request path as-is. A base with
    // no path at all ("http://hub:5002") leaves it empty; the request line
    // needs at least "/".
    if (prefix.empty()) prefix = "/";
    for (int attempt = 0; attempt < 2; ++attempt) {
        try {
            httplib::Client cli(host.c_str(), port);
            cli.set_connection_timeout(LLM_API_CONNECT_TIMEOUT_SECONDS, 0);
            cli.set_read_timeout(read_timeout_sec, 0);
            auto res = cli.Post(prefix, headers, body, "application/json");
            if (!res) {
                out.status = 0;
                out.error  = "connection failed";
                continue;   // retry once
            }
            out.status = res->status;
            if (res->status >= 200 && res->status < 300) {
                out.ok    = true;
                out.body  = res->body;
                out.error.clear();
                return out;
            }
            out.error = "HTTP " + std::to_string(res->status);
            if (res->status < 500) return out;   // 4xx: not our fault to retry
            // 5xx: fall through to the single retry.
        } catch (const std::exception& e) {
            out.status = 0;
            out.error  = std::string("request failed: ") + e.what();
            // fall through to the single retry
        }
    }
    return out;
}

}  // namespace remote_api
