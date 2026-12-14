#pragma once

#include <cctype>
#include <string>
#include <cstdlib>
#include <iostream>
#include <filesystem>
#include <system_error>

// ── Version ──────────────────────────────────────────────────────────
#define JIC_VERSION "0.3.0"

// ── GPU backend ──────────────────────────────────────────────────────
// Set by CMake (jic_configure_gpu) to whatever llama.cpp was compiled with.
// The fallback matters: a build path that forgets to define it must read as
// "off" rather than fail to compile, because the only wrong answer here is a
// binary that CLAIMS a GPU backend it does not have.
#ifndef JIC_GPU_BACKEND
#define JIC_GPU_BACKEND "off"
#endif

// ── Network ──────────────────────────────────────────────────────────
const int PORT = 8080;

// ── Embeddings ───────────────────────────────────────────────────────
const int EMBEDDING_DIM = 768;  // nomic-embed-text-v1.5 → 768 dimensions

// ── Chunking ─────────────────────────────────────────────────────────
const int CHUNK_SIZE    = 1500; // characters per chunk (target)
const int CHUNK_OVERLAP = 200;  // overlap between adjacent chunks

// ── Retrieval ────────────────────────────────────────────────────────
const int MAX_CONTEXT_CHUNKS = 5;   // chunks sent to the LLM
const int SEARCH_CANDIDATES  = 30;  // candidates pulled before re-ranking

// ── ZIM library (kiwix-serve), optional ──────────────────────────────
// A third retriever beside vector and BM25, enabled only when JIC_KIWIX_URL
// points at a reachable kiwix-serve. See src/kiwix_client.h for why this is
// spoken to over HTTP rather than linked (libzim is GPLv2+, JIC is MIT).
//
// The timeouts are the whole safety story: the library must never be able to
// make the appliance feel broken, so a stalled container costs one query at
// most and then gets cached as unhealthy for a minute.
const int    KIWIX_CANDIDATES            = 10; // hits pulled into the RRF pool
const int    KIWIX_CONNECT_TIMEOUT_SECONDS = 1;
const int    KIWIX_READ_TIMEOUT_SECONDS    = 3;
const int    KIWIX_PROBE_TTL_SECONDS       = 60;
const int    KIWIX_MAX_BOOKS             = 50; // catalog entries read for /status
const size_t KIWIX_MAX_RESPONSE_BYTES    = 4u * 1024u * 1024u;
// A ZIM article is whole-page, not a pre-chunked passage, so it is truncated
// to roughly one local chunk's worth before being handed to the LLM.
const size_t KIWIX_MAX_ARTICLE_CHARS     = 4000;

// ── LLM ──────────────────────────────────────────────────────────────
const int LLM_CONTEXT_SIZE   = 8192;  // n_ctx — token window
const int LLM_MAX_TOKENS     = 1024;  // max tokens in a generated response
const int LLM_BATCH_SIZE     = 512;

// ── Remote OpenAI-compatible backend timeouts ────────────────────────
// Only used when the JIC_LLM_API_BASE / JIC_EMBEDDING_API_BASE remote
// backend is configured (see src/openai_client.h). A chat completion can
// legitimately take a while on a shared pool, so its read timeout is
// generous; embeddings should be quick and get a tight one. Connection
// timeout is shared and deliberately short: an unreachable pool should
// fail fast, not hang the request.
const int LLM_API_CONNECT_TIMEOUT_SECONDS      = 5;
const int LLM_API_READ_TIMEOUT_SECONDS         = 120;
const int EMBEDDING_API_READ_TIMEOUT_SECONDS   = 30;

// ── Request limits ───────────────────────────────────────────────────
const size_t MAX_REQUEST_BODY  = 1 * 1024 * 1024; // 1 MB JSON body cap
const size_t MAX_QUERY_CHARS   = 8000;            // longest accepted question
const size_t MAX_CONV_ID_CHARS = 128;
const size_t MAX_CONVERSATIONS = 200;             // bounded history map

// Largest single file accepted by POST /api/upload. cpp-httplib's payload
// limit is global, so this also caps how much ANY request can buffer — kept
// modest to bound that exposure. Large curated documents are pulled by the
// server-side importer (curl), not through an upload body, so this only needs
// to fit a user's own document; the /query and /api/import handlers separately
// reject bodies over MAX_REQUEST_BODY.
const size_t MAX_UPLOAD_BYTES  = 32u * 1024u * 1024u; // 32 MB per uploaded file

// ── Ingestion ────────────────────────────────────────────────────────
const size_t MAX_DOCUMENT_CHARS = 8u * 1000u * 1000u; // per-document text cap
const int    FILE_SETTLE_SECONDS = 10; // skip files modified more recently

// ── Environment helpers ──────────────────────────────────────────────
inline std::string env_or(const char* key, const std::string& fallback) {
    const char* v = getenv(key);
    return (v && *v) ? std::string(v) : fallback;
}

inline int env_or_int(const char* key, int fallback) {
    const char* v = getenv(key);
    if (!v || !*v) return fallback;
    try { return std::stoi(v); } catch (...) { return fallback; }
}

// ── Paths (overridable via environment) ──────────────────────────────
inline std::string get_db_path() {
    return env_or("JIC_DB_PATH", "data/jic.db");
}

inline std::string get_sources_dir() {
    return env_or("JIC_SOURCES_DIR", "public/sources");
}

inline int get_scan_interval_sec() {
    int s = env_or_int("JIC_SCAN_INTERVAL_SEC", 30);
    return s < 5 ? 5 : s;
}

// Cross-origin access is disabled unless explicitly configured.
// Set JIC_CORS_ORIGIN to an origin (or "*") to allow API calls from
// other web origins. This governs who may call THIS server.
inline std::string get_cors_origin() {
    return env_or("JIC_CORS_ORIGIN", "");
}

// The reverse direction: which servers the UI THIS instance serves is allowed
// to call. The page's own Content-Security-Policy decides that, and it is
// `connect-src 'self'` by default — so the bundled UI can only talk to the
// server that served it, which is correct for an appliance and wrong for a
// deployment where someone points the UI at a different backend.
//
// Space-separated origins, appended to connect-src. Empty (the default) keeps
// the policy at 'self'. Note this is only needed when JIC serves the page: a
// UI hosted on static hosting is governed by that host's policy instead.
inline std::string get_connect_src() {
    return env_or("JIC_CONNECT_SRC", "");
}

// ── Model paths (overridable via environment) ────────────────────────
// The directory that holds the GGUF model files. Overridable so a deploy
// whose bind mount lands somewhere other than ./gguf_models can point the
// server at the real location instead of silently running degraded.
inline std::string get_gguf_dir() {
    return env_or("JIC_GGUF_DIR", "./gguf_models");
}

inline std::string get_llm_model_path() {
    return get_gguf_dir() + "/" +
           env_or("LLM_GGUF_FILE", "gemma-4-E4B-it-Q4_0.gguf");
}

inline std::string get_embedding_model_path() {
    return get_gguf_dir() + "/" +
           env_or("EMBEDDING_GGUF_FILE", "embeddinggemma-300M-qat-Q4_0.gguf");
}

// Absolute, resolved form of the model directory — computed once (cwd is
// stable at /app in the container). Never throws: a missing directory is a
// normal state (the whole point of degraded mode), so this must be safe to
// call from the /status handler on every poll.
inline std::string resolved_gguf_dir() {
    static const std::string cached = [] {
        std::error_code ec;
        auto abs = std::filesystem::weakly_canonical(get_gguf_dir(), ec);
        return ec ? get_gguf_dir() : abs.string();
    }();
    return cached;
}

// Human-readable diagnostic for logs when a model fails to load: the exact
// resolved path, whether the file is actually there (and its size), and if
// not, what the directory *does* contain — so "LLM missing" stops being a
// mystery. Error-code-safe throughout; never throws.
inline std::string describe_model_path(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p(path);

    auto abs = fs::weakly_canonical(p, ec);
    std::string out = "resolved='" + (ec ? path : abs.string()) + "'";
    ec.clear();

    if (fs::exists(p, ec) && !ec) {
        auto sz = fs::file_size(p, ec);
        out += ec ? " [present, size unknown]"
                  : " [present, " + std::to_string(sz) + " bytes]";
        return out;
    }

    out += " [MISSING]";
    const fs::path dir = p.parent_path();
    ec.clear();
    auto dir_abs = fs::weakly_canonical(dir, ec);
    const std::string dir_shown = ec ? dir.string() : dir_abs.string();
    ec.clear();

    if (fs::is_directory(dir, ec) && !ec) {
        out += "; dir '" + dir_shown + "' contains: ";
        std::error_code it_ec;
        // Iterate with the error_code increment(): directory_iterator's
        // operator++ (used by range-for) THROWS on a mid-scan failure, which
        // would break this helper's never-throws contract and, in the loader
        // thread, terminate the process. increment(ec) reports instead.
        fs::directory_iterator it(dir, it_ec), end;
        if (it_ec) {
            // e.g. the dir exists but is not readable by this uid — exactly
            // the kind of thing that looks like "no models" but isn't.
            out += "(unreadable: " + it_ec.message() + ")";
        } else {
            int n = 0;
            for (; !it_ec && it != end; it.increment(it_ec)) {
                if (n++) out += ", ";
                out += it->path().filename().string();
                if (n >= 20) { out += ", …"; break; }
            }
            if (n == 0) out += "(empty)";
        }
    } else if (ec) {
        // is_directory() itself failed (e.g. the parent is not traversable):
        // report the actual reason instead of mislabelling it "does not exist".
        out += "; dir '" + dir_shown + "' is unreadable: " + ec.message();
    } else {
        out += "; dir '" + dir_shown + "' does not exist";
    }
    return out;
}

inline std::string get_llm_model_name() {
    return env_or("LLM_MODEL", "gemma4:e4b");
}

inline std::string get_embedding_model_name() {
    return env_or("EMBEDDING_MODEL", "gemini-embedding-2");
}

// ── Remote OpenAI-compatible inference backend (optional) ────────────
// When JIC_LLM_API_BASE / JIC_EMBEDDING_API_BASE are set, the chat LLM
// and/or the embeddings are served by a REMOTE OpenAI-compatible endpoint
// (e.g. the Companion Hub) and the corresponding local GGUF is never
// loaded. Unset (the default) leaves the local llama.cpp path untouched.
// See src/openai_client.h for the client and architecture.md §8 for the
// table. Bases are ROOT URLs: JIC appends /v1/chat/completions or
// /v1/embeddings itself.

// True when `s` is plausible as an OpenAI-style model id: non-empty, no
// whitespace, made only of characters model ids use. A display name like
// "Gemini Embedding 2" must NOT be sent as an id, while "nomic-embed-text"
// may be. Unit-tested in tests/unit/test_openai_parse.cpp.
inline bool looks_like_model_id(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '.' || c == '_' || c == '-' ||
            c == ':' || c == '/')
            continue;
        return false;   // whitespace, commas, quotes, …: that is a label
    }
    return true;
}

inline std::string get_llm_api_base() {
    return env_or("JIC_LLM_API_BASE", "");
}

inline bool remote_chat_enabled() {
    return !get_llm_api_base().empty();
}

inline std::string get_llm_api_key() {
    return env_or("JIC_LLM_API_KEY", "");
}

// Model id sent in the chat request body. JIC_LLM_API_MODEL wins; otherwise
// fall back to LLM_MODEL (the display name doubles as an id in practice —
// "gemma4:e4b" is a valid id shape).
inline std::string get_llm_api_model() {
    return env_or("JIC_LLM_API_MODEL", get_llm_model_name());
}

inline std::string get_embedding_api_base() {
    return env_or("JIC_EMBEDDING_API_BASE", "");
}

inline bool remote_embeddings_enabled() {
    return !get_embedding_api_base().empty();
}

inline std::string get_embedding_api_key() {
    return env_or("JIC_EMBEDDING_API_KEY", "");
}

// Model id sent in the embeddings request body. JIC_EMBEDDING_API_MODEL
// wins; otherwise the EMBEDDING_MODEL display name is used ONLY when it
// looks like a model id — otherwise a sane default that matches the
// indexed dimension (nomic-embed-text → 768 = EMBEDDING_DIM).
inline std::string get_embedding_api_model() {
    const std::string v = env_or("JIC_EMBEDDING_API_MODEL", "");
    if (!v.empty()) return v;
    const std::string display = get_embedding_model_name();
    if (looks_like_model_id(display)) return display;
    return "nomic-embed-text";
}

// ── Content import (catalog + upload) ─────────────────────────────────
// The curated manifest the /api/catalog + /api/import endpoints read, and the
// fetcher script they exec to download vetted catalog items. Both are baked
// into the image (see Dockerfile); overridable for local runs and tests.
inline std::string get_catalog_path() {
    return env_or("JIC_CATALOG_PATH", "sources.yaml");
}

inline std::string get_fetcher_path() {
    return env_or("JIC_FETCHER_PATH", "/app/bin/fetch-sources");
}

// Catalog import reaches out to the network. Allow locking it down for
// air-gapped deployments (uploading local files stays available regardless).
inline bool network_import_enabled() {
    const char* v = getenv("JIC_DISABLE_NETWORK_IMPORT");
    return !(v && *v);
}
