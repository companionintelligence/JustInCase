<h1 align="center">Just In Case</h1>

<p align="center"><strong>Offline emergency knowledge search.</strong></p>

[![release](https://img.shields.io/badge/release-not%20published-757575?style=flat-square)](https://github.com/companionintelligence/JustInCase/releases)
[![platform](https://img.shields.io/badge/platform-Docker%20%C2%B7%20Linux%20%C2%B7%20macOS%2FWindows%20hosts-0a6358?style=flat-square)](https://github.com/companionintelligence/JustInCase)
[![License](https://img.shields.io/badge/license-PolyForm%20Noncommercial%201.0.0-2b7a3d?style=flat-square)](LICENSE)
[![Discord](https://img.shields.io/badge/chat-Discord-5865F2?style=flat-square&logo=discord&logoColor=white)](https://discord.com/invite/yQp9hwpzAa)

<p align="center"><a href="https://ci.computer/jic">Website</a> · <a href="LICENSE">License</a> · <a href="https://discord.com/invite/yQp9hwpzAa">Community</a> · <a href="https://docs.ci.computer/docs/reference/open-source-systems">Systems map</a> · <a href="architecture.md">Documentation</a></p>

<p align="center">
  <a href="https://ci.computer/jic"><img src="https://img.shields.io/badge/Open%20JustInCase-Open%20JustInCase-0a6358?style=for-the-badge&logo=googlechrome&logoColor=white" alt="Open JustInCase" height="30"></a>
</p>

JIC is a self-contained, LLM-powered conversational search engine that runs entirely offline on commodity hardware. You feed it emergency PDFs — survival guides, medical references, agricultural manuals, engineering resources — and it lets you ask questions in natural language and get grounded, source-attributed answers. No cloud, no network, no JVM, no Python. Just C++ and a few GGUF model files.

> **Research project.** Do not rely on this for real-world use at this time. Use at your own risk.

---

## Interface

A single-page, fully-offline UI on the [Companion Intelligence design system](https://github.com/companionintelligence/CI-Common/tree/main/styles) — CI phthalo-mist accent (`--primary` `#0a6358` / `#c5e8dc`), self-hosted fonts (no CDN), and a light + dark theme toggle persisted to `localStorage`. The whole front end is dependency-free vanilla JS in [`public/`](public/) (`index.html`, `app.js`, `style.css`); it talks to the C++ server over three endpoints — `GET /status`, `GET /api/library`, `POST /query`.

Every screen below is a real headless render of `public/index.html` captured in **both themes**. Screens marked _(needs backend)_ are driven by the native `jic-server` responses (`/status`, `/api/library`, `/query`); their captures use representative response payloads so the genuine client render path is exercised — the layout, tokens, and formatting are real, the document counts and answer text are illustrative.

### Welcome · empty state

First load, no conversation yet: the brand hero, suggested-question chips, and the system/library panels. This is exactly what renders before any backend responds — the status pill reads "Server unreachable" until `jic-server` is up.

| Dark | Light |
| --- | --- |
| ![Welcome screen, dark theme](docs/ui/justincase-dark.png) | ![Welcome screen, light theme](docs/ui/justincase-light.png) |

### Conversation · grounded answer with citations _(needs backend)_

A question answered from the field library: the user bubble, the markdown-formatted grounded answer, the expandable **Sources** accordion with per-document match scores, and the sidebar showing live system status (engine online, index size, model, uptime) and the category-grouped document library.

| Dark | Light |
| --- | --- |
| ![Grounded answer with sources, dark theme](docs/ui/justincase-conversation-dark.png) | ![Grounded answer with sources, light theme](docs/ui/justincase-conversation-light.png) |

### Degraded · language model missing _(needs backend)_

Graceful degradation when the GGUF models aren't present. The warning banner explains how to fix it, the status pill reads "LLM missing", and the engine shows "degraded" — but the library stays browsable and `/query` answers `503` rather than erroring. This is the `llm_loaded: false` branch of `/status`.

| Dark | Light |
| --- | --- |
| ![LLM-missing degraded state, dark theme](docs/ui/justincase-degraded-dark.png) | ![LLM-missing degraded state, light theme](docs/ui/justincase-degraded-light.png) |

### Mobile · library drawer _(needs backend)_

Narrow-viewport layout (≤ 920 px): the field library collapses into an off-canvas drawer toggled from the top bar, sliding in over a dimmed backdrop.

| Dark | Light |
| --- | --- |
| ![Mobile library drawer, dark theme](docs/ui/justincase-mobile-dark.png) | ![Mobile library drawer, light theme](docs/ui/justincase-mobile-light.png) |

> The theme toggle, suggested-question chips, sidebar drawer, and welcome/empty state render with no backend — they are pure client-side UI. The populated system status, indexed document library, grounded answers, and citations require the native `jic-server` (C++ + llama.cpp); the captures above exercise the real render path with representative server payloads. Token/theme conformance is enforced in CI by [`scripts/vendor-brand.sh --check`](scripts/vendor-brand.sh), which verifies the vendored `public/assets/brand/` bundle against CI-Common's published SHA256SUMS, so the phthalo `--primary` and dark/light contracts stay honest.

## Why

We lean heavily on ChatGPT, Claude, Google, and similar services for even simple practical questions — _how do I wire batteries to a solar panel_, _what causes lower-right abdominal pain_. During a prolonged crisis those services may not be available. JIC bridges that gap: an offline conversational interface to actionable emergency knowledge that fits on a single machine.

Background thinking on the problem space is in the [docs/](docs/) folder: [typical emergency questions](docs/1100-questions.md), [user personas](docs/1200-persona.md), [data categorisation](docs/1300-categorization.md), [high-value sources](docs/1400-sources.md), [target hardware](docs/1500-hardware.md), and [architecture notes](docs/1600-architecture.md).

---


## How it fits together

A separate ingestion process parses and chunks documents into a local SQLite hybrid index; the query service retrieves passages and sends only those passages to the local GGUF model.

```mermaid
flowchart LR
  Sources[Local PDFs and optional fetched content] --> Ingest[Ingestion process]
  Ingest --> Index[(SQLite FTS5 and vector index)]
  Query[UI or API question] --> Retrieve[Hybrid retrieval]
  Index --> Retrieve
  Retrieve --> Model[Local llama.cpp model]
  Model --> Answer[Grounded answer with citations]
```

## How it works

The system is written in C++17 and compiles to two binaries: a server and an ingestion worker. Both link against [llama.cpp](https://github.com/ggml-org/llama.cpp) for LLM inference and embeddings, [MuPDF](https://github.com/ArtifexSoftware/mupdf) for PDF text extraction, and SQLite with [sqlite-vec](https://github.com/asg017/sqlite-vec) and FTS5 for hybrid search. The server uses [cpp-httplib](https://github.com/yhirose/cpp-httplib) for HTTP. The default LLM is Google Gemma 4 E4B Mobile (Q4_0, ~4.3 GB, [Google AI Core](https://ai.google.dev/gemma/docs/core)); embeddings use Gemini Embedding 2 / EmbeddingGemma (768-dimensional, ~265 MB).

**Content lives in volumes, not in the image.** The container image holds only the binaries and the web UI; the document library (`jic-sources` volume), the search index (`jic-data` volume), and the GGUF models (`./gguf_models` bind mount) are all provisioned at runtime. That keeps the image small, lets you update the library without rebuilding, and means a `docker compose down -v` is the only thing that can delete your data.

```mermaid
flowchart LR
    B["Browser"] -->|":8080"| S["jic-server\nUI · /query · /status · /api/library"]
    S <--> DB[("jic-data volume\nSQLite: vec0 + FTS5")]
    S --> V[("jic-sources volume\nPDF/TXT library")]
    I["jic-ingestion\nMuPDF → chunk → embed"] --> V
    I --> DB
    F["content-fetch\n(opt-in profile)"] -->|"sources.yaml,\nverified downloads"| V
    M[("./gguf_models\nread-only")] -.-> S & I
```

| Component | What it does | Where |
|---|---|---|
| `jic-server` | Hybrid retrieval (vector + BM25 → RRF), grounded generation, web UI, library API | `src/server.cpp` |
| `jic-ingestion` | Watches the library, extracts text in-process with MuPDF, chunks (~1500 chars, 200 overlap), embeds, indexes | `src/ingestion.cpp` |
| `content-fetch` | One-shot library downloader: seeds starter docs, fetches the curated manifest with checksum/magic-byte verification and atomic writes | `helper-scripts/fetch-source-data.sh` |
| Web UI | Dependency-free vanilla JS matching the [ci.computer](https://ci.computer) brand; live library panel, citations, dark/light | `public/` |

**Schema at a glance** — one SQLite file (`data/jic.db`, WAL) holds the entire index:

| Object | Type | Purpose |
|---|---|---|
| `chunks` | table | Chunk text + provenance (filename, order) |
| `vec_chunks` | sqlite-vec `vec0` | 768-d embeddings, ANN search |
| `chunks_fts` | FTS5 | BM25 lexical index (trigger-synced) |
| `processed_files` | table | Ingestion bookkeeping → `/api/library` |

The full implementation reference — query/ingestion pipelines, ER diagram, API contract, security model, failure modes, all as diagrams and tables — is in **[architecture.md](architecture.md)**.

Docker is used only for packaging — there is no runtime dependency on it. You can build and run natively if you prefer.

---


## Features

| Feature | What it provides |
|---|---|
| **Local document ingestion** | Parse, chunk and index offline PDFs and knowledge packs. |
| **Hybrid search** | Combine SQLite full-text search with vector similarity. |
| **Grounded answers** | Use local GGUF models to answer from retrieved passages with citations. |
| **Offline library** | Keep normal search and query local; network fetch is opt-in. |


## Quickstart

You need [Docker and Docker Compose](https://docs.docker.com/get-docker/), roughly 4 GB of disk for models, and whatever space your library requires (the full curated catalog is ~350 MB).

### 1. Download models

Models must be present before starting Docker — they are not fetched at runtime.

```bash
./helper-scripts/fetch-models.sh
```

This places two GGUF files in `./gguf_models/`: `gemma-4-E4B-it-Q4_0.gguf` (~4.3 GB, Google Gemma 4 E4B Mobile) and `embeddinggemma-300M-qat-Q4_0.gguf` (~265 MB, Gemini Embedding 2 / EmbeddingGemma).

### 2. Build and run

```bash
docker compose up --build -d
```

The multi-stage Docker build compiles everything from source, then starts the server on port 8080 and the ingestion worker alongside it.

### 3. Load the library

JIC does not bake data into the image. A curated, URL-verified manifest of 143 emergency documents, each tagged with its redistribution status (clean, local-only or unverified; see the header of sources.yaml) lives in [sources.yaml](sources.yaml) — survival manuals, austere medicine, food preservation, water/power engineering, emergency comms, open textbooks, Kiwix ZIMs, and KA-Lite media packs.

Download content using tiered profiles:

```bash
# Default core emergency PDFs (~350 MB)
./helper-scripts/fetch-source-data.sh --profile core

# High-priority Kiwix emergency & medical ZIMs (~20 GB)
./helper-scripts/fetch-source-data.sh --profile emergency-zims

# Full encyclopedic ZIMs: Wikipedia Maxi, Gutenberg, WikiHow (~240 GB)
./helper-scripts/fetch-source-data.sh --profile full-zims

# Or inside Docker Compose
docker compose --profile fetch run --rm content-fetch
```

**Creating your own BitTorrent archives:**
To package large media sets or local documentation folders into `.torrent` files and magnet URIs:
```bash
./helper-scripts/create-torrent.sh /path/to/my-media-folder -o my_pack.torrent
```

The fetcher seeds the volume with any repo-committed starter documents, then downloads the manifest (atomically — the ingester never sees partial files). The ingestion worker picks up new files within ~30 seconds and indexes them; progress is visible in the web UI's library panel.

To add your own documents directly:

```bash
docker compose cp my-manual.pdf jic-server:/app/public/sources/100_Survival/
```

Once models and sources are loaded, no internet connection is required.

### 4. Ask questions

The web UI is at [http://localhost:8080](http://localhost:8080). You can also query the API directly:

### User flow at a glance

| # | You do | JIC does |
|---|---|---|
| 1 | `fetch-models.sh` | GGUF models land in `./gguf_models/` |
| 2 | `docker compose up --build -d` | Server + ingestion start; UI live (degraded until models present) |
| 3 | `--profile fetch run content-fetch` | Library volume seeded + verified catalog downloaded |
| 4 | wait ≤ 30 s | New documents are discovered, chunked, embedded, indexed — watch the library panel fill |
| 5 | ask a question | Hybrid search grounds the LLM; answer cites its sources |
| 6 | click a citation | Original document opens from `/sources/...` |
| 7 | `docker compose cp my.pdf jic-server:/app/public/sources/<category>/` | Your own documents join the index on the next scan |

```bash
curl -s -X POST http://localhost:8080/query \
  -H "Content-Type: application/json" \
  -d '{"query": "How do I purify water in the wild?"}'
```

| Endpoint | Method | Purpose |
|---|---|---|
| `/query` | POST | RAG question answering (`query`, optional `conversation_id`, `use_context`) |
| `/status` | GET | Version, uptime, model/index state |
| `/api/library` | GET | Indexed documents with category and chunk counts |
| `/sources/<path>` | GET | The source documents themselves |

---

## Configuration

To swap the LLM, set `LLM_GGUF_FILE` in the environment or edit `docker-compose.yml`. Any GGUF-format instruction-tuned model should work. A few reasonable options for different hardware budgets:

| Model | Parameters | RAM | Notes |
|---|---|---|---|
| **Gemma 4 E4B** (default) | 4B effective | ~6 GB | State of the art instruction following & disaster reasoning |
| Llama 3.2 3B | 3B | ~3 GB | Fast lightweight option for low-RAM appliances |
| Gemma 2 2B | 2B | ~2.5 GB | Ultra-lightweight footprint |
| Llama 3.1 8B | 8B | ~6 GB | Strong long-context synthesis |

Additional environment knobs (all optional):

| Variable | Default | Purpose |
|---|---|---|
| `JIC_SOURCES_DIR` | `public/sources` | Library location |
| `JIC_DB_PATH` | `data/jic.db` | SQLite index location |
| `JIC_SCAN_INTERVAL_SEC` | `30` | Ingestion scan cadence |
| `JIC_CORS_ORIGIN` | _(unset — CORS disabled)_ | Allow cross-origin API access for a specific origin |
| `SENTRY_DSN` | _(unset — reporting inert)_ | Enables opt-out error reporting. See [docs/1700-error-reporting.md](docs/1700-error-reporting.md) |
| `CI_TELEMETRY` | _(unset)_ | `off` disables error reporting even with a DSN configured |
| `CI_LOCAL_ONLY` | _(unset)_ | `true` disables all phone-home; beats `CI_TELEMETRY` |
| `JIC_LLM_API_BASE` / `JIC_LLM_API_KEY` / `JIC_LLM_API_MODEL` | _(unset — local GGUF)_ | Remote OpenAI-compatible chat backend. The base is a ROOT URL; JIC appends `/v1/chat/completions`. When set, the chat GGUF is never loaded |
| `JIC_EMBEDDING_API_BASE` / `JIC_EMBEDDING_API_KEY` / `JIC_EMBEDDING_API_MODEL` | _(unset — local GGUF)_ | Same for embeddings (`/v1/embeddings`). The endpoint's vector width is probed at startup; anything other than 768 dimensions is refused |

Error reporting is **opt-out** but only exists in images built with
`--build-arg JIC_SENTRY=1`; the default build links no Sentry SDK at all. JIC
ships **no minidumps** — a memory image of this process would contain the
user's questions and documents. See
[docs/1700-error-reporting.md](docs/1700-error-reporting.md).

## Security posture

The appliance is hardened by default: containers run as a non-root user with a read-only root filesystem, all capabilities dropped, and `no-new-privileges` set. The server sends a strict Content-Security-Policy on HTML, rejects oversized request bodies (1 MB) and queries (8 000 chars), validates all input (client errors are 400s, never 500s), and ships with CORS disabled — same-origin only — unless `JIC_CORS_ORIGIN` is set. If the GGUF models are missing the server degrades gracefully: the UI and library stay reachable and `/query` answers 503.

## Testing

```bash
make -C tests/unit                 # chunker + telemetry gate/scrubber unit tests
./helper-scripts/test-config.sh    # static config/consistency lint
./helper-scripts/test-server.sh    # runtime tests against a live server
helper-scripts/fetch-source-data.sh --validate   # manifest lint
```

CI runs all of the above plus a Playwright screenshot gate before publishing the container image.

---

<!-- companion-hub-readme-deep-review -->

## Offline library sizing

The library is intentionally layered so a small emergency reference set can be installed before adding larger offline encyclopedias. Approximate sizes below are the values documented by this project; actual downloads vary by release.

| Library tier | Approximate download | Use
|---|---:|---|
| Core emergency PDFs | 350 MB | Start here for essential reference material |
| High-priority Kiwix ZIMs | 20 GB | Broader emergency and medical references |
| Full encyclopedic ZIMs | 240 GB | Wikipedia, Project Gutenberg, and WikiHow collections |

```mermaid
xychart-beta
    title "Approximate offline library download size (GB)"
    x-axis ["Core PDFs", "Emergency/medical", "Full collections"]
    y-axis "GB" 0 --> 250
    bar [0.35, 20, 240]
```

Download only the tiers that fit your storage budget. The application grounds answers in the local library and reports when a backend/model is unavailable; see the interface examples above for that degraded state.

## Contributing

Work in progress — contributions welcome. See the [Discord](https://discord.com/invite/yQp9hwpzAa) for discussion. Content additions to [sources.yaml](sources.yaml) must be public-domain or explicitly redistributable, with the license recorded — see [docs/1400-sources.md](docs/1400-sources.md) for the research backlog (Project NOMAD, PrepperDisk, Kiwix and friends).

## License

Just In Case is free for noncommercial use under the [PolyForm Noncommercial License 1.0.0](https://polyformproject.org/licenses/noncommercial/1.0.0). The full text is in [LICENSE](LICENSE); common questions are answered in the [License FAQ](docs/License-FAQ.md). Versions published before 2026-10-29 were MIT-licensed; see [NOTICE.md](NOTICE.md).

## Brand

The UI's colours and type are the Companion Intelligence canon, vendored from CI-Common's
brand bundle into `public/assets/brand/` (`tokens.css` / `tokens.json`, Manrope + JetBrains
Mono). `scripts/vendor-brand.sh <version>` refreshes it from the
`@companionintelligence/tokens@<version>` release; `scripts/vendor-brand.sh --check` (CI)
verifies the files against the bundle's `SHA256SUMS`. Never edit the vendored files; see
CI-Common `CONSUMING.md`, Route B.
