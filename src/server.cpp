// ── JIC Server ───────────────────────────────────────────────────────
//
// Serves the web UI and handles /query (RAG), /status and /api/library.
// Uses SQLite hybrid search (vector + BM25 via RRF) for retrieval.

#include <algorithm>
#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <thread>
#include <filesystem>
#include <cstring>
#include <chrono>
#include <mutex>
#include <atomic>
#include <csignal>
#include <cctype>
#include <cerrno>
#include <spawn.h>
#include <sys/wait.h>
#include <typeinfo>
#include <unistd.h>

#include "httplib.h"
#include "llama.h"
#include "nlohmann/json.hpp"
#include "config.h"
#include "telemetry.h"
#include "types.h"
#include "text_utils.h"
#include "embeddings.h"
#include "llm.h"
#include "sqlite_vec_index.h"
#include "catalog.h"
#include "kiwix_client.h"

namespace fs = std::filesystem;
using json = nlohmann::json;

// ═════════════════════════════════════════════════════════════════════
// Global state
// ═════════════════════════════════════════════════════════════════════

static SQLiteVecIndex*      g_index      = nullptr;   // set once before listen()

// The models are loaded by a background thread (see model_loader) while request
// handlers may already be running on cpp-httplib's worker pool. These pointers
// only ever transition null → loaded exactly once and never revert, so plain
// acquire/release atomics are a correct, lock-free way to publish them: a reader
// sees either null (→ 503 / no context) or a fully-constructed object.
static std::atomic<EmbeddingGenerator*> g_embeddings{nullptr};
static std::atomic<LLMGenerator*>       g_llm{nullptr};

static httplib::Server*     g_server     = nullptr;
static std::atomic<bool>    g_running{true};

static const auto g_start_time = std::chrono::steady_clock::now();

// Cached status — avoids re-reading the entire DB on every request
static std::atomic<int>     g_chunk_count{0};
static std::atomic<int>     g_file_count{0};

static void refresh_counts() {
    if (g_index) {
        g_chunk_count.store(g_index->chunk_count());
        g_file_count.store(g_index->processed_file_count());
    }
}

// Optional ZIM library. Disabled unless JIC_KIWIX_URL is set; see
// src/kiwix_client.h for the licence reason it is a service and not a library.
static KiwixClient g_kiwix;

// One retrieved passage, whatever produced it. `origin` is carried through to
// the citation so the UI — and the reader — can tell a curated field manual
// from an encyclopedia article.
struct Passage {
    std::string label;   // filename, or "<Book> — <Article>"
    std::string text;
    float       score = 0.0f;
    std::string origin;  // "library" | "zim"
};

// Fold ZIM hits into an existing passage list on the SAME RRF scale the local
// retrievers use, so one comparable ordering comes out.
//
// This deliberately does NOT rank neutrally. A local chunk can be scored by two
// retrievers (vector AND BM25) and so tops out near 2/(k+1), while a ZIM hit
// has one retriever and tops out near 1/(k+1). The curated emergency corpus
// therefore outranks the encyclopedia whenever both match, which is the
// behaviour we want: FM 21-76 should beat a Wikipedia article on boiling water.
// The library is reach, not the primary source.
static void append_zim_passages(const std::string& query, std::vector<Passage>& out) {
    if (!g_kiwix.healthy()) return;

    const float rrf_k = 60.0f;
    for (const auto& hit : g_kiwix.search(query, KIWIX_CANDIDATES)) {
        std::string text = g_kiwix.article_text(hit, KIWIX_MAX_ARTICLE_CHARS);
        if (text.empty()) text = hit.snippet;   // snippet is better than nothing
        if (trim(text).empty()) continue;       // …but an empty hit is dropped

        const std::string book = hit.book.empty() ? std::string("library") : hit.book;
        out.push_back({book + " — " + hit.title,
                       text,
                       1.0f / (rrf_k + static_cast<float>(hit.rank)),
                       "zim"});
    }
}

// Conversation history
struct ConversationHistory {
    std::vector<std::pair<std::string, std::string>> messages;
    std::chrono::system_clock::time_point last_activity;
};
static std::map<std::string, ConversationHistory> g_conversations;
static std::mutex g_conv_mutex;

// Drop conversations idle for over an hour, and bound the map so a
// client minting fresh conversation IDs cannot grow memory unbounded.
static void prune_conversations_locked() {
    auto now = std::chrono::system_clock::now();
    for (auto it = g_conversations.begin(); it != g_conversations.end(); ) {
        auto age = std::chrono::duration_cast<std::chrono::hours>(
                now - it->second.last_activity).count();
        it = (age >= 1) ? g_conversations.erase(it) : std::next(it);
    }
    while (g_conversations.size() > MAX_CONVERSATIONS) {
        auto oldest = g_conversations.begin();
        for (auto it = g_conversations.begin(); it != g_conversations.end(); ++it)
            if (it->second.last_activity < oldest->second.last_activity)
                oldest = it;
        g_conversations.erase(oldest);
    }
}

// ═════════════════════════════════════════════════════════════════════
// Request validation
// ═════════════════════════════════════════════════════════════════════

static bool valid_conversation_id(const std::string& id) {
    if (id.empty() || id.size() > MAX_CONV_ID_CHARS) return false;
    for (char c : id) {
        if (!std::isalnum(static_cast<unsigned char>(c)) &&
            c != '_' && c != '-') return false;
    }
    return true;
}

static void send_error(httplib::Response& res, int status, const std::string& msg) {
    res.status = status;
    res.set_content(json({{"error", msg}}).dump(), "application/json");
}

// ═════════════════════════════════════════════════════════════════════
// /query handler
// ═════════════════════════════════════════════════════════════════════

static void handle_query(const httplib::Request& req, httplib::Response& res) {
    // Degraded mode: the server runs without GGUF models so the UI and
    // /status stay reachable, but /query needs the LLM. Load the pointer
    // once here and use that local for the rest of the request (it cannot
    // revert to null), so there is no check-then-use race with the loader.
    LLMGenerator* llm = g_llm.load(std::memory_order_acquire);
    if (!llm) {
        // Point at the *resolved* model directory (honours JIC_GGUF_DIR), the
        // same value /status reports, rather than a hardcoded path.
        send_error(res, 503,
                   "Language model not loaded yet — it loads automatically once "
                   "the GGUF files are present in " + resolved_gguf_dir() +
                   ". The document library stays browsable in the meantime.");
        return;
    }

    // ── Parse & validate input (client errors → 400, not 500) ───────
    if (req.body.size() > MAX_REQUEST_BODY) {   // /query is small JSON, not an upload
        send_error(res, 413, "Request body too large");
        return;
    }
    json rj;
    try {
        rj = json::parse(req.body);
    } catch (const std::exception&) {
        send_error(res, 400, "Request body must be valid JSON");
        return;
    }

    if (!rj.contains("query") || !rj["query"].is_string()) {
        send_error(res, 400, "Missing required string field: query");
        return;
    }
    std::string query = rj["query"];
    if (query.empty() || query.size() > MAX_QUERY_CHARS) {
        send_error(res, 400, "query must be between 1 and " +
                   std::to_string(MAX_QUERY_CHARS) + " characters");
        return;
    }

    std::string conv_id = "default";
    if (rj.contains("conversation_id") && rj["conversation_id"].is_string()) {
        conv_id = rj["conversation_id"];
        if (!valid_conversation_id(conv_id)) {
            send_error(res, 400, "conversation_id may only contain "
                       "letters, digits, '_' and '-' (max 128 chars)");
            return;
        }
    }

    bool use_context = true;
    if (rj.contains("use_context") && rj["use_context"].is_boolean())
        use_context = rj["use_context"];

    try {
        json response;
        response["conversation_id"] = conv_id;

        // ── Retrieve conversation history ───────────────────────────
        std::vector<std::pair<std::string, std::string>> history;
        {
            std::lock_guard<std::mutex> lock(g_conv_mutex);
            prune_conversations_locked();
            auto it = g_conversations.find(conv_id);
            if (it != g_conversations.end()) history = it->second.messages;
        }

        // ── Build context from documents ────────────────────────────
        std::string context;
        json matches = json::array();

        EmbeddingGenerator* emb = g_embeddings.load(std::memory_order_acquire);
        if (use_context) {
            std::vector<Passage> passages;

            // ── Local corpus: vector + BM25, already fused by RRF ────
            if (emb && g_chunk_count.load() > 0) {
                auto q_emb = emb->get_embedding(query);

                // Empty = the query could not be embedded; skip vector search
                // rather than feeding a bad vector into the index (answer the
                // question without retrieved context).
                if (!q_emb.empty()) {
                    for (auto& r : g_index->hybrid_search(
                                 q_emb, query, MAX_CONTEXT_CHUNKS, SEARCH_CANDIDATES))
                        passages.push_back({r.filename, r.text, r.score, "library"});
                }
            }

            // ── ZIM library: a third retriever, when one is mounted ──
            // Outside the emb/chunk_count guard on purpose: a box with an empty
            // local index but a Wikipedia ZIM attached can still answer, and
            // that is precisely the fresh-install case.
            append_zim_passages(query, passages);

            std::stable_sort(passages.begin(), passages.end(),
                             [](const Passage& a, const Passage& b) { return a.score > b.score; });
            if (passages.size() > static_cast<size_t>(MAX_CONTEXT_CHUNKS))
                passages.resize(MAX_CONTEXT_CHUNKS);

            std::set<std::string> seen_labels;
            for (int i = 0; i < static_cast<int>(passages.size()); i++) {
                auto& p = passages[i];
                context += "[REFERENCE " + std::to_string(i + 1)
                        + " from " + p.label + "]\n"
                        + p.text + "\n"
                        + "[END REFERENCE " + std::to_string(i + 1) + "]\n\n";

                if (seen_labels.insert(p.label).second) {
                    matches.push_back({
                        {"filename", p.label},
                        {"text", p.text.substr(0, 250) + "..."},
                        {"score", p.score},
                        {"origin", p.origin}
                    });
                }
            }
        }

        // ── Assemble prompt ─────────────────────────────────────────
        std::string prompt;

        if (!context.empty()) {
            if (context.length() > 6000) {
                context = context.substr(0, 6000)
                        + "\n[REMAINING CONTENT TRUNCATED]\n";
            }
            prompt += "REFERENCE MATERIALS:\n" + context + "\n"
                   +  "Using the above references, answer the following question.\n\n";
        }

        if (!history.empty()) {
            prompt += "Previous conversation:\n";
            size_t start = history.size() > 10 ? history.size() - 10 : 0;
            for (size_t i = start; i < history.size(); i++)
                prompt += history[i].first + ": " + history[i].second + "\n";
            prompt += "\n";
        }

        prompt += "User: " + query + "\n\nAssistant:";

        // ── Generate ────────────────────────────────────────────────
        std::string answer = llm->generate(prompt);

        // ── Update conversation history ─────────────────────────────
        {
            std::lock_guard<std::mutex> lock(g_conv_mutex);
            auto& conv = g_conversations[conv_id];
            conv.messages.push_back({"User", query});
            conv.messages.push_back({"Assistant", answer});
            conv.last_activity = std::chrono::system_clock::now();
            if (conv.messages.size() > 20)
                conv.messages.erase(conv.messages.begin(),
                                    conv.messages.begin() + 2);
        }

        response["answer"]  = answer;
        response["matches"] = matches;
        res.set_content(response.dump(), "application/json");

    } catch (const std::exception& e) {
        std::cerr << "query error: " << e.what() << std::endl;
        // Deliberately NOT reporting e.what(): an error raised in here quotes
        // the offending input, which at this point is the user's own question
        // or a chunk of one of their own documents. The exception's type is
        // non-user-derived and is what actually identifies the bug.
        jic::telemetry::capture(jic::telemetry::Level::Error, "query handler failed",
                                {{"exception_type", typeid(e).name()}});
        send_error(res, 500, "Internal error while answering the query");
    }
}

// ═════════════════════════════════════════════════════════════════════
// /status handler (uses cached counts)
// ═════════════════════════════════════════════════════════════════════

// Cheap, never-throwing existence check for /status (the file may sit on a
// missing or read-only mount; error_code overload keeps this safe to poll).
static bool model_file_present(const std::string& path) {
    std::error_code ec;
    return fs::exists(path, ec) && !ec;
}

static void handle_status(const httplib::Request&, httplib::Response& res) {
    auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - g_start_time).count();

    json status;
    status["version"]            = JIC_VERSION;
    status["uptime_seconds"]     = uptime;
    status["documents_indexed"]  = g_chunk_count.load();
    status["files_processed"]    = g_file_count.load();
    status["llm_loaded"]         = (g_llm.load() != nullptr);
    status["embeddings_loaded"]  = (g_embeddings.load() != nullptr);
    status["llm_model"]          = get_llm_model_name();
    status["embedding_model"]    = get_embedding_model_name();
    // Diagnostics: where the server is actually looking for models, and
    // whether the GGUF files are present there — so "LLM missing" is
    // self-explanatory (wrong mount path vs. files not yet provisioned).
    status["gguf_dir"]               = resolved_gguf_dir();
    status["llm_gguf_present"]       = model_file_present(get_llm_model_path());
    status["embedding_gguf_present"] = model_file_present(get_embedding_model_path());
    // Whether this process is reporting errors, and if not, why. Deliberately
    // never includes the DSN. This is how an operator (and the gate probe)
    // confirms the kill switches actually took effect on a running container.
    status["telemetry"] = {
        {"enabled", jic::telemetry::is_active()},
        {"reason",  to_string(jic::telemetry::settings().disabled_reason)},
        {"crash_handler", jic::telemetry::is_active() &&
                          jic::telemetry::settings().crash_handler ? "inproc" : "off"},
        {"minidumps", false},
    };
    // Inference backend. `backend` is compiled in (see CMakeLists
    // jic_configure_gpu) and `requested_gpu_layers` is what the environment
    // asked for — reported as two fields precisely because they can disagree:
    // llama.cpp ignores n_gpu_layers on a CPU-only build without complaining,
    // so "off" plus a non-zero request is the signature of an operator who
    // thinks they have GPU acceleration and does not.
    status["inference"] = {
        {"backend", JIC_GPU_BACKEND},
        {"requested_gpu_layers", env_or_int("JIC_N_GPU_LAYERS", 0)},
        // Which backends are remote (JIC_LLM_API_BASE /
        // JIC_EMBEDDING_API_BASE set). The bases are operator configuration,
        // reported so a mis-pointed base is visible on /status; the API keys
        // are never reported.
        {"chat_backend",        remote_chat_enabled() ? "remote" : "local"},
        {"chat_api_base",       get_llm_api_base()},
        {"chat_api_model",      remote_chat_enabled() ? get_llm_api_model() : std::string("")},
        {"embeddings_backend",  remote_embeddings_enabled() ? "remote" : "local"},
        {"embeddings_api_base", get_embedding_api_base()},
        {"embeddings_api_model", remote_embeddings_enabled() ? get_embedding_api_model() : std::string("")},
    };
    // Retrieval-space health. `dim` is what this build indexes; `mismatch`
    // is non-empty when the index on disk was written by a different
    // embedding model — vectors from two models are not comparable even at
    // the same width, and that is otherwise invisible at query time.
    status["embedding_space"] = {
        {"dim", EMBEDDING_DIM},
        {"mismatch", g_index ? g_index->meta_get("mismatch") : std::string("")},
    };
    // The optional ZIM library. `configured` and `reachable` are reported
    // separately on purpose: "you asked for a library and it is not answering"
    // is a different operator problem from "you never asked for one", and the
    // UI must not show a broken-looking library to someone who never mounted
    // one. Book titles come from kiwix's own catalog, so the panel names what
    // is actually mounted rather than what a config file claims.
    {
        const bool configured = g_kiwix.configured();
        const bool reachable  = configured && g_kiwix.healthy();
        json zim;
        zim["configured"] = configured;
        zim["reachable"]  = reachable;
        zim["url"]        = g_kiwix.base_url();
        json titles = json::array();
        if (reachable) for (const auto& b : g_kiwix.books()) titles.push_back(b);
        zim["books"]      = titles;
        zim["book_count"] = titles.size();
        status["zim_library"] = zim;
    }
    res.set_content(status.dump(), "application/json");
}

// ═════════════════════════════════════════════════════════════════════
// /api/library handler — what is actually in the knowledge base
// ═════════════════════════════════════════════════════════════════════

static void handle_library(const httplib::Request&, httplib::Response& res) {
    json files = json::array();
    int total_chunks = 0;

    if (g_index) {
        const fs::path sources_root = get_sources_dir();
        for (const auto& e : g_index->list_processed_files()) {
            std::error_code ec;
            auto size = fs::file_size(sources_root / e.filename, ec);

            // Category = first path component ("100_Survival/x.pdf")
            std::string category = "Uncategorized";
            auto slash = e.filename.find('/');
            if (slash != std::string::npos && slash > 0)
                category = e.filename.substr(0, slash);

            files.push_back({
                {"filename",   e.filename},
                {"category",   category},
                {"chunks",     e.num_chunks},
                {"indexed_at", e.processed_at},
                {"size_bytes", ec ? 0 : static_cast<long long>(size)},
                {"status",     e.num_chunks > 0 ? "indexed" : "skipped"}
            });
            total_chunks += e.num_chunks;
        }
    }

    json out;
    out["files"]        = files;
    out["total_files"]  = files.size();
    out["total_chunks"] = total_chunks;
    res.set_content(out.dump(), "application/json");
}

// ═════════════════════════════════════════════════════════════════════
// Content import & upload
//
// Two ways to grow the library at runtime, both writing into the sources
// volume where the ingestion service auto-indexes new files:
//   • POST /api/import — download a vetted catalog collection. The server
//     execs the bundled fetcher, which only ever contacts the fixed URLs in
//     the image-baked manifest, so there is no arbitrary-URL / SSRF surface.
//   • POST /api/upload — accept a user's own PDF/TXT (works fully offline).
// GET /api/catalog lists what is available and what is already installed.
// ═════════════════════════════════════════════════════════════════════

extern char** environ;

// One import at a time — a collection download can take minutes; this guards
// against a client spawning many concurrent fetchers.
static std::atomic<bool> g_import_running{false};

static bool str_ends_with(const std::string& s, const std::string& suf) {
    return s.size() >= suf.size() &&
           s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

// Reduce a browser-supplied filename to a safe basename: no path components,
// no traversal, a conservative character set. Returns "" if nothing usable.
static std::string sanitize_upload_filename(const std::string& raw) {
    std::string name = fs::path(raw).filename().string();   // strip any path
    std::string out;
    for (char c : name) {
        unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '.' || c == '_' || c == '-' ||
            c == ' ' || c == '(' || c == ')')
            out += c;
    }
    while (!out.empty() && (out.front() == ' ' || out.front() == '.'))
        out.erase(out.begin());
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    if (out.empty() || out.size() > 200) return "";
    if (out.find("..") != std::string::npos) return "";
    return out;
}

// Category must match the taxonomy pattern NNN_Alpha (e.g. 200_Medical); this
// alone forbids path separators and traversal.
static bool valid_upload_category(const std::string& c) {
    if (c.size() < 5 || c.size() > 40) return false;
    if (!std::isdigit((unsigned char)c[0]) || !std::isdigit((unsigned char)c[1]) ||
        !std::isdigit((unsigned char)c[2]) || c[3] != '_') return false;
    for (size_t i = 4; i < c.size(); i++)
        if (!std::isalpha((unsigned char)c[i])) return false;
    return true;
}

// Download one catalog collection by exec-ing the bundled fetcher. Uses
// posix_spawn with an explicit argv (never a shell), so the collection id —
// already validated against the catalog — cannot be interpreted as a command.
// Runs on a detached worker thread; clears the single-flight flag when done.
static void run_import_collection(std::string collection) {
    std::string fetcher  = get_fetcher_path();
    std::string manifest = get_catalog_path();
    std::string dest     = get_sources_dir();

    std::vector<std::string> args = {
        fetcher, "--manifest", manifest, "--dest", dest,
        "--collection", collection
    };
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    std::cout << "Import: fetching collection '" << collection << "'" << std::endl;
    pid_t pid = 0;
    int rc = posix_spawn(&pid, fetcher.c_str(), nullptr, nullptr,
                         argv.data(), environ);
    if (rc == 0) {
        int status = 0;
        waitpid(pid, &status, 0);
        std::cout << "Import: collection '" << collection << "' done (exit "
                  << (WIFEXITED(status) ? WEXITSTATUS(status) : -1) << ")" << std::endl;
    } else {
        std::cerr << "Import: failed to spawn fetcher (" << get_fetcher_path()
                  << "): " << std::strerror(rc) << std::endl;
    }
    g_import_running.store(false);
}

// GET /api/catalog — the importable catalog, grouped by collection, with an
// "installed" flag per item (file already present in the sources volume).
static void handle_catalog(const httplib::Request&, httplib::Response& res) {
    Catalog cat = parse_catalog(get_catalog_path());
    const fs::path sources_root = get_sources_dir();

    json cols = json::array();
    for (const auto& c : cat.collections) {
        json items = json::array();
        int installed = 0;
        for (const auto& it : cat.items) {
            if (it.collection != c.id) continue;
            std::error_code ec;
            bool present = fs::exists(sources_root / it.category / it.filename, ec) && !ec;
            if (present) installed++;
            items.push_back({
                {"filename",  it.filename},
                {"category",  it.category},
                {"title",     it.title},
                {"license",   it.license},
                {"size",      it.size},
                {"installed", present}
            });
        }
        cols.push_back({
            {"id",          c.id},
            {"name",        c.name},
            {"description", c.description},
            {"count",       items.size()},
            {"installed",   installed},
            {"items",       items}
        });
    }
    json out;
    out["collections"]    = cols;
    out["import_enabled"] = network_import_enabled();
    out["importing"]      = g_import_running.load();
    // error_handler_t::replace: never throw out of the handler if a manifest
    // string contains an invalid UTF-8 byte — emit a replacement char instead.
    res.set_content(out.dump(-1, ' ', false, json::error_handler_t::replace),
                    "application/json");
}

// POST /api/import  { "collection": "<id>" } — start downloading a collection.
static void handle_import(const httplib::Request& req, httplib::Response& res) {
    if (!network_import_enabled()) {
        send_error(res, 403, "Catalog import over the network is disabled on this deployment.");
        return;
    }
    if (req.body.size() > MAX_REQUEST_BODY) {   // this endpoint needs only tiny JSON
        send_error(res, 413, "Request body too large");
        return;
    }
    json rj;
    try { rj = json::parse(req.body); }
    catch (const std::exception&) { send_error(res, 400, "Request body must be valid JSON"); return; }

    if (!rj.contains("collection") || !rj["collection"].is_string()) {
        send_error(res, 400, "Missing required string field: collection");
        return;
    }
    std::string collection = rj["collection"];

    // Validate against the catalog (a closed set) AND as a strict slug —
    // defence in depth, even though posix_spawn never involves a shell.
    Catalog cat = parse_catalog(get_catalog_path());
    if (!cat.find_collection(collection)) {
        send_error(res, 404, "Unknown collection id");
        return;
    }
    for (char c : collection)
        if (!(std::islower((unsigned char)c) || std::isdigit((unsigned char)c) || c == '-')) {
            send_error(res, 400, "Invalid collection id");
            return;
        }

    bool expected = false;
    if (!g_import_running.compare_exchange_strong(expected, true)) {
        send_error(res, 409, "An import is already in progress.");
        return;
    }
    try {
        std::thread(run_import_collection, collection).detach();
    } catch (const std::exception& e) {
        g_import_running.store(false);   // never leave the flag wedged
        std::cerr << "Import: could not start worker: " << e.what() << std::endl;
        send_error(res, 503, "Could not start the import worker; please retry.");
        return;
    }

    res.status = 202;
    json out;
    out["status"]     = "started";
    out["collection"] = collection;
    res.set_content(out.dump(), "application/json");
}

// POST /api/upload  (multipart: file=<pdf|txt>, category=NNN_Name)
static void handle_upload(const httplib::Request& req, httplib::Response& res) {
    if (!req.is_multipart_form_data()) {
        send_error(res, 400, "Expected multipart/form-data");
        return;
    }
    if (!req.has_file("file")) {   // clean 400 rather than risk a throw on a missing field
        send_error(res, 400, "Missing form field: file");
        return;
    }
    auto file = req.get_file_value("file");
    std::string category = req.has_file("category")
                         ? req.get_file_value("category").content
                         : (req.has_param("category") ? req.get_param_value("category") : "");

    if (!valid_upload_category(category)) {
        send_error(res, 400, "Invalid category (expected NNN_Name, e.g. 200_Medical)");
        return;
    }
    std::string fn = sanitize_upload_filename(file.filename);
    if (fn.empty()) { send_error(res, 400, "Invalid or missing filename"); return; }

    // Validate the extension case-insensitively (ingestion lowercases it, so
    // e.g. FOO.PDF is a valid PDF and must pass the same gate here).
    std::string ext_lc = fn;
    for (char& c : ext_lc) c = static_cast<char>(std::tolower((unsigned char)c));
    const bool is_pdf = str_ends_with(ext_lc, ".pdf");
    const bool is_txt = str_ends_with(ext_lc, ".txt");
    if (!is_pdf && !is_txt) {
        send_error(res, 400, "Only .pdf or .txt files can be indexed");
        return;
    }
    if (file.content.empty()) { send_error(res, 400, "Empty file"); return; }
    if (file.content.size() > MAX_UPLOAD_BYTES) {
        send_error(res, 413, "File exceeds the size limit");
        return;
    }
    if (is_pdf && file.content.compare(0, 4, "%PDF") != 0) {
        send_error(res, 400, "File does not look like a PDF");
        return;
    }

    std::error_code ec;
    fs::path dir = fs::path(get_sources_dir()) / category;
    fs::create_directories(dir, ec);
    if (ec) { send_error(res, 500, "Could not create the category directory"); return; }

    // Refuse when the volume is nearly full, so uploads can't fill the disk and
    // wedge the search index / DB. Fails CLOSED: if free space can't even be
    // queried, reject rather than write blindly.
    std::error_code space_ec;
    auto space = fs::space(dir, space_ec);
    if (space_ec || space.available < file.content.size() + (64ull << 20)) {
        send_error(res, 507, "Not enough free space in the library volume");
        return;
    }

    fs::path target = dir / fn;
    if (fs::exists(target, ec)) {
        send_error(res, 409, "A file with that name already exists in this category");
        return;
    }
    // Unique temp name so two concurrent uploads never write the same .part
    // (the ".part" suffix is not an ingestible extension, so a transient temp
    // is never indexed).
    static std::atomic<uint64_t> upload_seq{0};
    fs::path part = dir / (fn + "." + std::to_string(upload_seq.fetch_add(1)) + ".part");
    {
        std::ofstream o(part, std::ios::binary | std::ios::trunc);
        if (!o) { send_error(res, 500, "Could not write the file"); return; }
        o.write(file.content.data(), static_cast<std::streamsize>(file.content.size()));
        if (!o.good()) { o.close(); fs::remove(part, ec); send_error(res, 500, "Write failed"); return; }
    }
    // Finalise atomically WITHOUT clobbering: link() fails with EEXIST if the
    // target appeared meanwhile, closing the check-then-rename race. The
    // ingester never sees the .part (not an ingestible extension).
    if (link(part.c_str(), target.c_str()) != 0) {
        int e = errno;
        fs::remove(part, ec);
        if (e == EEXIST) {
            send_error(res, 409, "A file with that name already exists in this category");
        } else {
            send_error(res, 500, "Could not finalise the file");
        }
        return;
    }
    fs::remove(part, ec);   // drop the temporary hard link; target remains

    std::cout << "Upload: stored " << category << "/" << fn
              << " (" << file.content.size() << " bytes)" << std::endl;
    json out;
    out["status"]   = "ok";
    out["category"] = category;
    out["filename"] = fn;
    res.set_content(out.dump(), "application/json");
}

// ═════════════════════════════════════════════════════════════════════
// Background thread: refresh cached counts every 10 s
// ═════════════════════════════════════════════════════════════════════

static void count_refresher() {
    int tick = 0;
    while (g_running.load()) {
        if (tick % 20 == 0) refresh_counts();   // every 10 s
        tick++;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}

// ═════════════════════════════════════════════════════════════════════
// Background thread: load the GGUF models as soon as they are available
//
// Models are large, host-provisioned files that may not be present when the
// container starts (fresh install, the CI publish gate's empty gguf_models/,
// or files dropped into the volume later). Rather than fail or block startup,
// the server comes up immediately in degraded mode and this thread keeps
// trying to load each model until it succeeds — so provisioning the GGUF
// files "just works" without a restart, exactly as the ingestion service
// auto-indexes new documents.
// ═════════════════════════════════════════════════════════════════════

// A model is safe to load only once its file exists AND has stopped changing
// (mtime older than the settle window): this avoids mmap-ing a file that is
// still being copied in, which could later fault with SIGBUS on access.
static bool model_file_ready(const std::string& path) {
    std::error_code ec;
    if (!fs::exists(path, ec) || ec) return false;
    auto mtime = fs::last_write_time(path, ec);
    if (ec) return false;
    return (fs::file_time_type::clock::now() - mtime)
               > std::chrono::seconds(FILE_SETTLE_SECONDS);
}

static void model_loader() {
    bool warned_emb = false,      warned_llm = false;       // "waiting for file"
    bool warned_emb_fail = false, warned_llm_fail = false;  // "present but won't load"

    // Remote OpenAI-compatible backends (JIC_LLM_API_BASE /
    // JIC_EMBEDDING_API_BASE): nothing to wait for on disk — the generator
    // "loads" on its first init() and its own init() probes/fails loudly.
    // Read once: the env does not change under a running process.
    const bool emb_remote = remote_embeddings_enabled();
    const bool llm_remote = remote_chat_enabled();

    while (g_running.load()) {
        // Load each model independently and only into an *empty* slot — never
        // reload over an already-loaded pointer (that would leak a multi-GB
        // model on every scan). Publish with a release store so a concurrent
        // handler that acquire-loads a non-null pointer sees a fully-built
        // object. On failure, delete the local and leave the slot null.
        if (g_running.load() &&
            g_embeddings.load(std::memory_order_acquire) == nullptr) {
            const std::string path = get_embedding_model_path();
            if (emb_remote || model_file_ready(path)) {
                auto* e = new EmbeddingGenerator();
                if (e->init()) {
                    g_embeddings.store(e, std::memory_order_release);
                    if (emb_remote) {
                        std::cout << "Embedding backend: remote "
                                  << get_embedding_api_base() << " model "
                                  << get_embedding_api_model()
                                  << " — semantic search enabled" << std::endl;
                    } else {
                        std::cout << "Embedding model loaded — semantic search enabled ("
                                  << describe_model_path(path) << ")" << std::endl;
                    }
                } else {
                    delete e;   // frees any partial state; retry next scan
                    if (!warned_emb_fail) {   // don't re-log every scan
                        if (emb_remote) {
                            std::cerr << "Remote embedding backend failed its "
                                         "startup probe — will keep retrying"
                                      << std::endl;
                        } else {
                            std::cerr << "Embedding model present but failed to load "
                                         "(corrupt or incompatible?) — "
                                       << describe_model_path(path)
                                       << "; will keep retrying" << std::endl;
                        }
                        // Once per process, not once per scan. The GGUF file
                        // NAME is operator configuration (EMBEDDING_GGUF_FILE),
                        // not user content; describe_model_path() is not sent
                        // because it enumerates the directory.
                        jic::telemetry::capture(
                            jic::telemetry::Level::Error, "embedding model present but failed to load",
                            {{"gguf_file", env_or("EMBEDDING_GGUF_FILE",
                                                  "nomic-embed-text-v1.5.Q4_K_M.gguf")}});
                        warned_emb_fail = true;
                    }
                }
            } else if (!warned_emb) {
                std::cout << "Waiting for embedding model — "
                          << describe_model_path(path) << std::endl;
                warned_emb = true;
            }
        }

        // Re-check g_running between the two loads: a model load can take
        // seconds and cannot be interrupted mid-flight, so a SIGTERM that
        // arrives during the embedding load must not then kick off the (much
        // larger) LLM load and blow past Docker's stop grace.
        if (g_running.load() &&
            g_llm.load(std::memory_order_acquire) == nullptr) {
            const std::string path = get_llm_model_path();
            if (llm_remote || model_file_ready(path)) {
                auto* l = new LLMGenerator();
                if (l->init()) {
                    g_llm.store(l, std::memory_order_release);
                    if (llm_remote) {
                        std::cout << "Chat backend: remote "
                                  << get_llm_api_base() << " model "
                                  << get_llm_api_model()
                                  << " — /query now available" << std::endl;
                    } else {
                        std::cout << "LLM loaded — /query now available ("
                                  << describe_model_path(path) << ")" << std::endl;
                    }
                } else {
                    delete l;
                    if (!warned_llm_fail) {   // don't re-log every scan
                        if (llm_remote) {
                            std::cerr << "Remote chat backend request failed "
                                         "during startup — will keep retrying"
                                      << std::endl;
                        } else {
                            std::cerr << "LLM present but failed to load "
                                         "(corrupt or incompatible?) — "
                                       << describe_model_path(path)
                                       << "; will keep retrying" << std::endl;
                        }
                        jic::telemetry::capture(
                            jic::telemetry::Level::Error, "LLM present but failed to load",
                            {{"gguf_file", env_or("LLM_GGUF_FILE",
                                                  "Llama-3.2-3B-Instruct-Q4_K_M.gguf")}});
                        warned_llm_fail = true;
                    }
                }
            } else if (!warned_llm) {
                std::cout << "Waiting for LLM — "
                          << describe_model_path(path) << std::endl;
                warned_llm = true;
            }
        }

        // Nothing left to do once both are up.
        if (g_embeddings.load(std::memory_order_acquire) != nullptr &&
            g_llm.load(std::memory_order_acquire) != nullptr)
            break;

        // Interruptible wait: poll g_running every 250 ms so shutdown is prompt.
        const int wait = get_scan_interval_sec();
        for (int i = 0; i < wait * 4 && g_running.load(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

// ═════════════════════════════════════════════════════════════════════
// main
// ═════════════════════════════════════════════════════════════════════

static void handle_shutdown_signal(int) {
    g_running.store(false);
    if (g_server) g_server->stop();
}

int main() {
    std::cout << "═══════════════════════════════════════════" << std::endl;
    std::cout << "  JIC Server " << JIC_VERSION
              << "  (SQLite hybrid search)" << std::endl;
    std::cout << "═══════════════════════════════════════════" << std::endl;

    // ── Error reporting ──────────────────────────────────────────────
    // First, so a failure anywhere below is reportable. Opt-out and
    // DSN-gated; see src/telemetry.h and docs/1700-error-reporting.md.
    // Installed before our own SIGINT/SIGTERM handlers so sentry-native's
    // fatal-signal handler chain is established first.
    jic::telemetry::init("ci-just-in-case-server");
    jic::telemetry::install_terminate_handler();
    std::cout << jic::telemetry::status_line() << std::endl;

    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT,  handle_shutdown_signal);
    std::signal(SIGTERM, handle_shutdown_signal);

    // ── llama backend ────────────────────────────────────────────────
    llama_backend_init();
    llama_log_set([](enum ggml_log_level level, const char* text, void*) {
        if (level >= GGML_LOG_LEVEL_ERROR) fprintf(stderr, "%s", text);
    }, nullptr);
    ggml_backend_load_all();

    // ── Models (loaded in the background) ─────────────────────────────
    // Missing GGUF models must not kill or stall the server: the CI publish
    // gate (and a fresh install before models are provisioned) runs the
    // container with an empty gguf_models/. The server serves the UI and
    // /status immediately; the model_loader thread loads the models as soon
    // as they appear — no restart required — and /query answers 503 until
    // then. Reporting the resolved directory up front makes a mis-pointed
    // bind mount obvious in the logs instead of a silent degraded run.
    std::cout << "Model directory: " << resolved_gguf_dir()
              << " — models load in the background as they become available"
              << std::endl;

    // ── Optional remote OpenAI-compatible backends ────────────────────
    // When a JIC_LLM_API_BASE / JIC_EMBEDDING_API_BASE is set, the
    // corresponding GGUF is NEVER loaded — the generator talks HTTP instead
    // (see src/openai_client.h). Logged once at startup so an operator can
    // see the intent before the loader thread runs; unset = local path,
    // byte-for-byte the shipped behaviour.
    if (remote_chat_enabled())
        std::cout << "chat backend: remote " << get_llm_api_base()
                  << " model " << get_llm_api_model() << std::endl;
    if (remote_embeddings_enabled())
        std::cout << "embedding backend: remote " << get_embedding_api_base()
                  << " model " << get_embedding_api_model() << std::endl;

    // ── SQLite index ─────────────────────────────────────────────────
    const std::string db_path = get_db_path();
    fs::create_directories(fs::path(db_path).parent_path());
    g_index = new SQLiteVecIndex();
    if (!g_index->open(db_path)) {
        std::cerr << "DB open failed: " << db_path << std::endl;
        // A startup failure the operator cannot see any other way on a headless
        // appliance. The path is configuration, not user content, and the
        // scrubber collapses a home directory in it either way.
        jic::telemetry::capture(jic::telemetry::Level::Fatal, "index database failed to open",
                                {{"db_path", db_path}});
        jic::telemetry::shutdown();
        return 1;
    }

    refresh_counts();
    std::cout << "Index: " << g_chunk_count.load() << " chunks, "
              << g_file_count.load() << " files" << std::endl;

    // ── Optional ZIM library ────────────────────────────────────────
    // Unset by default, so the shipped behaviour is unchanged. The probe here
    // is only so the startup log tells an operator the truth once; a library
    // that goes away later just stops contributing hits.
    g_kiwix.configure(env_or("JIC_KIWIX_URL", ""));
    if (g_kiwix.configured()) {
        const bool up = g_kiwix.healthy();
        std::cout << "ZIM library: " << g_kiwix.base_url()
                  << (up ? "" : " (not reachable — answers will use the local corpus only)")
                  << std::endl;
        if (up) {
            const auto b = g_kiwix.books();
            std::cout << "ZIM library: " << b.size() << " book(s)";
            for (size_t i = 0; i < b.size() && i < 5; i++) std::cout << (i ? ", " : ": ") << b[i];
            std::cout << std::endl;
        }
    }

    // Background workers (joined on shutdown): count refresher + model loader.
    // The loader is started before listen() so the UI/degraded mode is served
    // immediately while models load; its first iteration attempts a load right
    // away, so models already present at boot come up promptly.
    std::thread refresher(count_refresher);
    std::thread loader(model_loader);

    // ── HTTP server ──────────────────────────────────────────────────
    httplib::Server svr;
    g_server = &svr;

    // Body cap. Raised to MAX_UPLOAD_BYTES so /api/upload can accept real
    // documents; cpp-httplib's limit is global, and on this single-user
    // appliance that upper bound on buffered request size is acceptable.
    svr.set_payload_max_length(MAX_UPLOAD_BYTES);
    svr.set_read_timeout(15, 0);
    svr.set_write_timeout(60, 0);

    // Security headers on every response
    httplib::Headers default_headers = {
        {"X-Frame-Options",        "DENY"},
        {"X-Content-Type-Options", "nosniff"},
        {"Referrer-Policy",        "strict-origin-when-cross-origin"}
    };

    // Cross-origin access is opt-in (JIC_CORS_ORIGIN); the bundled UI is
    // same-origin and needs nothing.
    const std::string cors_origin = get_cors_origin();
    if (!cors_origin.empty()) {
        default_headers.emplace("Access-Control-Allow-Origin",  cors_origin);
        default_headers.emplace("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        default_headers.emplace("Access-Control-Allow-Headers", "Content-Type");
        std::cout << "CORS enabled for origin: " << cors_origin << std::endl;
    }
    svr.set_default_headers(default_headers);

    // CSP for HTML only — a strict policy here would break in-browser PDF
    // viewing of /sources/ files in some browsers.
    //
    // connect-src is 'self' plus anything JIC_CONNECT_SRC names. Without that
    // the UI could only ever call the server that served it, so the backend
    // selector in the sidebar would fail with a policy violation rather than
    // a connection error — the most confusing failure available.
    const std::string extra_connect = get_connect_src();
    const std::string connect_src =
        extra_connect.empty() ? "'self'" : "'self' " + extra_connect;
    if (!extra_connect.empty()) {
        std::cout << "UI may connect to: " << connect_src << std::endl;
    }
    svr.set_post_routing_handler([connect_src](const httplib::Request&, httplib::Response& res) {
        auto ct = res.get_header_value("Content-Type");
        if (ct.find("text/html") != std::string::npos) {
            res.set_header("Content-Security-Policy",
                "default-src 'self'; script-src 'self'; style-src 'self'; "
                "img-src 'self' data:; connect-src " + connect_src + "; font-src 'self'; "
                "object-src 'none'; base-uri 'self'; form-action 'self'; "
                "frame-ancestors 'none'");
        }
    });

    // Serve static files from public/
    svr.set_mount_point("/", "public");

    // API routes
    svr.Post("/query",       handle_query);
    svr.Get ("/status",      handle_status);
    svr.Get ("/api/library", handle_library);
    svr.Get ("/api/catalog", handle_catalog);
    svr.Post("/api/import",  handle_import);
    svr.Post("/api/upload",  handle_upload);
    svr.Options(".*", [&cors_origin](const httplib::Request&, httplib::Response& res) {
        res.status = cors_origin.empty() ? 405 : 204;
    });

    std::cout << "Listening on port " << PORT << std::endl;
    svr.listen("0.0.0.0", PORT);

    // ── Shutdown (SIGTERM/SIGINT → svr.stop() → fall through) ───────
    std::cout << "Shutting down..." << std::endl;
    g_running.store(false);
    refresher.join();
    loader.join();   // finishes any in-flight load, then exits (see model_loader)

    // Safe to delete now: listen() has joined every request-handler worker,
    // and the loader thread is joined, so nothing else touches these pointers.
    delete g_embeddings.load();
    delete g_llm.load();
    delete g_index;
    llama_backend_free();
    // Bounded flush (2 s cap, see telemetry.h) — never delays container stop
    // past the grace period.
    jic::telemetry::shutdown();
    std::cout << "Bye." << std::endl;
    return 0;
}
