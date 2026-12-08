<p align="center">
  <img src="../FractalSQLforMariaDB.jpg" alt="FractalSQL for MariaDB" width="720">
</p>

# FractalSQL Feature Specification

FractalSQL is a tiered capability framework that runs discovery, reasoning,
and agentic workflows inside the MariaDB backend: no external RAG
middleware shuffling data between the database and the LLM. It provides a
progression from basic vector discovery to autonomous agentic reasoning.

---

## 🏗️ Capability Tiering Model

FractalSQL ships in two editions, each unlocking more of the four
capability tiers described below (Discovery → Cognition → Agency →
Analytics). The editions are a *build/licensing* axis; the capability tiers
are a *functional* axis. A single install belongs to one edition and
exposes whichever capability tiers that edition includes.

| Tier | Focus | Key Capabilities | Build / Requirement |
| --- | --- | --- | --- |
| **Community** | Discovery, Cognition, Agency | SFS Core, Sniper Search, Scout Discovery, In-DB Reasoning, Embeddings, 15 of the 16 Agents | Base UDF set (`fractalsql.so`), everything most installs need |
| **Enterprise** | Governance | Activation gating plus a real, tamper-evident ledger storage layer. See [Enterprise Tier](enterprise.md) for the full scope |

---

## 🔍 Tier 1: Discovery

FractalSQL has two ways to find rows. The **Stochastic Fractal Search (SFS)** engine treats
the problem as continuous optimization and powers `fractal_sfs_converge` and the diverse
**Scout** discovery; the **IVF index** gives fast, verified nearest-neighbour search over
your stored rows, like an index lookup in standard HNSW or IVFFlat, with exact distances
and a recall you can measure.

### Indexed Search (`fractal_search`, `fractal_index_*`)

`CALL fractal_index_create(table, column)` builds an index over the table's embedding column (the table needs a single-column numeric primary key to use as the row id), and `CALL fractal_search(table, column, query, k)` returns the `k` nearest rows to a query vector. With an index the search reads a few cells instead of every row, and it re-scores every candidate against the stored vector, so the distances it returns are **exact**: the index only chooses which rows to look at, it does not approximate the answer. Without an index the same call scans the table and returns the same distances, only slower. The nearest-row agents can search through an index too, off by default — see [Agency](api-agency.md). Building, refreshing and checking an index, and the search options, are in [Discovery](api-discovery.md#the-native-ivf-index-fractal_index_-and-the-indexed-fractal_search).



### Sniper Search (`fractal_sfs_converge`)
Pure SFS convergence to the single best point minimizing cosine distance to
a query. Also the corpus top-k search: pass a real inline corpus for top-k,
or an empty one (`''`) to run pure convergence with no corpus at all. It is
a "precision" tool for finding the absolute global minimum.

### Convergence Trace (`fractal_sfs_converge_debug`)
The same search with the corpus removed and the debug trace always on: no
top-k, just the walk's own trace on one query point, so you can see where the
search landed and how well it fit. Pass a `seed` for a byte-stable result --
left out, the walk is non-deterministic.

### Scout Discovery (`fractal_search_explore`)
An SFS population search blended with **Maximal Marginal Relevance (MMR)**
re-ranking, so the results cover the data's distinct basins of attraction
instead of the "mode collapse" common in top-K search. Scout Mode takes its
corpus as one inline argument. MariaDB's C UDF ABI can't run SQL against
the calling session and has no
table-returning UDFs at all, so there is no server-side table scan for it.

### Table-Backed Telemetry (`fractal_search_telemetry`)
A stored procedure that returns the $K$ nearest real table rows to a query
(`CALL fractal_search_telemetry(table, col, query, k, @result)`). This is
the ground-truth layer used by every table-backed agent.

---

## 🧠 Tier 2: Cognition

The Cognition tier adds a reasoning bridge to the SFS core, allowing it to
call LLMs and embedding models via a pluggable C provider interface. This
enables reasoning to happen *beside* the data.

### In-Database Reasoning (`fractal_reason`)
Dispatches a query and a context payload to a configured LLM provider.
`fractal_reason(session_id, query [, context])`. `session_id`
(`CONNECTION_ID()`) is required and first: `fractalsqld`, the daemon every
UDF body runs in, is one shared multithreaded process for every
connection's forwarded calls, not one process per connection.
Because it runs inside the backend, you can feed it the results of a Scout
search or a SQL query in one statement.

**Provider-agnostic**: the same `fractal_reason()` call works against
**AWS Bedrock (SigV4)**, **Azure OpenAI**, **GCP Vertex AI**, or **local
Ollama**. Switch providers by editing the provider keys
(`reasoning_url`, `reasoning_token`, `reasoning_plugin`, ...) in
`fractalsqld.conf` and running `fsqlctl reload` -- the change reaches the
tier on its next call, no restart; environment variables remain the
fallback for keys the conf omits (see [Reasoning Setup](reasoning-setup.md)
for the details). Local providers keep data on your own infrastructure;
cloud providers send it to that provider under your own account and
agreement (BAA-covered where your compliance posture requires it).

### Semantic Embeddings (`fractal_embed`)
Generates vectors from text using a purpose-trained embedding model,
`fractal_embed(session_id, input)`. Returns a `fractal_vector`
JSON-array-string (not a native array type: MariaDB has none across the
10.6-12.3 compat floor this repo targets). This removes the need for an
external embedding pipeline for many RAG use cases.

### Safe Text-to-SQL (`fractal_text_to_sql`)
Generates SQL from natural language, as a `CALL`-based stored procedure here
(`CALL fractal_text_to_sql(question, table_names_json, @sql, @err)`) rather
than a function, since the pipeline composes several C primitives via
SQL/PSM instead of running as a single UDF call. Four-stage safety
pipeline:
1. **GENERATE**: LLM produces a candidate, fenced-block extraction handled
   automatically.
2. **ALLOWLIST**: a hand-written lexical scanner rejects multi-statement,
   disallowed statement types, and `INTO OUTFILE`/`DUMPFILE`.
3. **REVIEW** (optional): a second LLM call critiques the candidate.
4. **EXPLAIN-equivalent**: `PREPARE`s (never executes) the candidate to
   catch column/type mismatches before returning the SQL.

---

## 🤖 Tier 3: Agency

The Agency tier composes the Discovery and Cognition primitives into
autonomous routines: 16 installable agent stored procedures, each a
productized recipe for a recurring pattern, built on 6 reusable Universal
Agent procedures you can also call directly. See
[`docs/api-agency.md`](api-agency.md) for the full argument reference,
examples, and notes.

### Agents

| Agent Procedure | Recipe | Reasoning |
| --- | --- | --- |
| `fractal_agent_anomaly_triage` | drift exponent on one entity's series → reasoning triage | ✓ |
| `fractal_agent_regime_triage` | DFA + drift over one series → reasoning triage | ✓ |
| `fractal_agent_track_anomaly` | trajectory deviation + heading DFA → reasoning triage | ✓ |
| `fractal_agent_detour_classify` | trajectory deviation + box-counting → reasoning classify | ✓ |
| `fractal_agent_network_coverage_alert` | spatial morphology + telemetry drift → reasoning alert | ✓ |
| `fractal_agent_allocate` | SFS Sharpe optimizer → reasoning rationale | ✓ |
| `fractal_agent_rebalance_sibling` | optimizer + trajectory search → reasoning rationale | ✓ |
| `fractal_agent_diverse_portfolios` (enterprise) | multi-restart SFS + diverse-select → reasoning rationale | ✓ |
| `fractal_agent_route_task` | nearest-capability search + budget accounting → reasoning rationale | ✓ |
| `fractal_agent_schedule_workload` | `fractal_sfs_converge` refine + nearest node → reasoning rationale | ✓ |
| `fractal_agent_outlier_intercept` | distance-to-bad-state safety barrier → reasoning justification | ✓ |
| `fractal_agent_patient_deterioration_triage` | cohort search + trajectory drift → reasoning triage | ✓ |
| `fractal_agent_data_analyst` | NL → SQL → reasoning analysis (SQL runs only with an explicit `auto_execute`) | ✓ |
| `fractal_agent_recall_hybrid` | cohort-restricted vector recall | — |
| `fractal_agent_recommend_diverse` | repulsion-diverse top-k | — |
| `fractal_agent_feedback_audit` | diversify loop + collapse detection | — |

### Universal Agents

The six building blocks the agents above compose. Every one is a plain
stored PROCEDURE with a trailing `OUT` parameter (a MariaDB C UDF can't run
SQL against the calling session), reaching its target table the same way
the table-backed Discovery primitives do. Call them directly to build your
own recipe.

| Procedure | What it does |
| --- | --- |
| `fractal_search_agent` | Embed a query, Scout-search a table, and reason over the matched rows. |
| `fractal_rag_agent` | Focused single-turn RAG: embed, Scout-search, and reason over the result. |
| `fractal_sql_agent` | Self-correcting NL-to-SQL, retrying on validation failure, with an optional auto-execute step. |
| `fractal_agent_plan_explore` | Scout-search-driven exploration of multiple non-overlapping strategy branches. |
| `fractal_agent_trajectory_predict` | Forecasts future state from a delta against a table's historical rows. |
| `fractal_agent_detect_loop` | Flags infinite/repetitive agent loops via SimHash state fingerprints and Brent's cycle detector, with a DFA drift check. |

### Safe Agency & Guardrails

To prevent "hallucination-driven" database corruption, the Agency tier
relies on two primary guardrails:

1. **The `PREPARE`-only barrier**: `fractal_text_to_sql`/`fractal_sql_agent`
   `PREPARE` (never `EXECUTE`) the generated SQL as part of validation. A
   malformed candidate is caught mechanically and fed back to the LLM for a
   retry, with nothing ever run against your session's transaction state
   during validation itself.
2. **The Deterministic Allowlist**: `t2s_allowed_statements`
   (`FRACTALSQL_TEXT_TO_SQL_ALLOWED_STATEMENTS` in the environment; set it
   in `fractalsqld.conf` and it reloads live -- a conf setting, not a
   per-role setting under any spelling) strictly limits the types of
   SQL the pipeline can generate (e.g., preventing `DROP TABLE` even if the
   LLM suggests it). Stored functions are refused too, whether called
   directly or through a view, unless the operator listed them in
   `t2s_allowed_routines`.

---

## 📐 Tier 4: Analytics

The final tier provides mathematical primitives for analyzing the "shape"
of data and state, turning raw vectors into actionable structural insights.

### Fractal Dimension Analysis
- **DFA (`fractal_dimension_dfa`)**: Analyzes the scaling exponent of a
  time series to distinguish between noise, random walks, and structured
  signals.
- **Box-Counting (`fractal_dimension_boxcount`)**: Measures the
  Minkowski-Bouligand dimension of a point cloud to evaluate spatial
  complexity.
- **Drift (`fractal_dimension_drift`)**: Detects regime changes by
  comparing the DFA exponent of a recent window against a baseline.

### Time-Series and Topology
- **Change-Point Localization (`fractal_change_point_detect`)**: Localizes
  where a series' mean or variance shifted, complementing DFA's overall
  characterization.
- **Periodogram (`fractal_periodogram`)**: Exact power spectrum (direct DFT for short series, FFT for longer ones)
  for cadence detection such as network beaconing or retry loops.
- **Spectral entropy (`fractal_spectrogram_entropy`)**: Per-window Shannon
  entropy of the power spectrum (0 = ordered tone, ~0.9 = noise); pair with
  `fractal_change_point_detect` to find when order is lost.
- **Persistence (`fractal_tda_persistence_diagram`)**: Exact 0-dimensional
  persistence over a point cloud's Vietoris-Rips filtration, plus the graph
  cycle rank as an informational Betti-number estimate.
- **SimHash (`fractal_state_fingerprint`)**: Folds a state vector into a
  Hamming-comparable fingerprint where nearly-identical states collide.
- **Cycle Detection (`fractal_cycle_detect`)**: Streaming Brent's algorithm
  over a fingerprint stream, one output per cycle closure.

### Domain-Specific Geometry
FractalSQL provides optimized routines for pre-extracted biological and
technical geometry: vascular networks (tortuosity, branch-density),
cortical folding (Gyrification Index), nerve plexus (density, dimension),
and morphological complexity (box-counting + lacunarity for segmented
masks).

### Portfolio Optimization
`fractal_optimize_portfolio` uses the SFS engine to solve
cardinality-constrained Sharpe-ratio maximization: the best $K$ assets in a
large universe without the exponential cost of a brute-force search.
`fractal_optimize_subset` generalizes the same search to value-weighted
allocation over any scored item list with per-item bounds.

### Vector Math
- **$L_p$ Distance (`fractal_vector_lp_distance`)**: Generalized distance
  for any $p > 0$ (for $0 < p < 1$ this is not a proper metric; use it
  explicitly, never as a silent default).
- **Quantization (`fractal_vector_quantize_int8` / `_binary`)**: 4x/32x
  per-vector compression with Hamming pre-filtering
  (`fractal_vector_hamming_distance`) ahead of a full-precision re-rank.
- **Canonical form (`fractal_vector` / `_from_text` / `_to_json`)**: A fixed
  binary layout -- uint16 dimension, uint16 reserved, then float32
  little-endian values -- carried as lowercase hex. Byte-stable across
  architectures, charset-safe, and storable in a `VARCHAR` or a `BLOB`
  column; every `fractal_vector_*` function accepts it as input as well as
  the JSON/CSV text form.

---

## 📈 Benchmarks & Scaling

### Native `VECTOR(n)` index vs. Scout Discovery

At 5000 vectors across 50 Gaussian clusters, dim=128 (a
**comparatively small** default, chosen deliberately): Scout Mode
(`fractal_search_explore`) has no server-side scan at all, so every call
re-sends the whole corpus as a client-supplied string, and at large row
counts that string would be hundreds of megabytes per query. See
`bench/README.md` for the full methodology and reasoning. This is a
real architectural ceiling, not a smaller-is-easier choice. Measured
directly against a real `mariadb:12.2` container:

- **Native `VECTOR(n)` index** (top-50) typically discovered **~1 cluster**,
  in single-digit milliseconds (measured: 4.6 ms avg).
- **Scout** (pop=50) typically discovered **~5-7 clusters**, roughly
  **40-45x slower** than the native index at this scale (measured: 197.5 ms
  avg, 43.3x slower, 4.7x more clusters discovered).

That tradeoff is the whole point of Scout Mode, not a hidden cost: it's
$O(N \times d)$ (linear scan) by design, and it's the only way here to
guarantee your LLM receives a genuinely diverse set of perspectives rather
than a single collapsed cluster. It is not a drop-in replacement for the
native index. Use it where diversity matters more than latency (curated
sub-corpora, not full-corpus top-k at scale).

### Storage: TEXT/JSON-string vs. native `VECTOR(n)`

There is no custom `fractal_vector` SQL type here
(MariaDB has no `CREATE TYPE`/type-modifier mechanism at all). The real comparison
is this repo's portable TEXT/JSON-array-string convention against MariaDB's
own built-in `VECTOR(n)` column type (11.7+). Measured at 5000 rows,
dim=128, MariaDB 12.2: `VECTOR(n)` is **~2.4x smaller on disk** (fixed 4
bytes/dim, architecturally fixed, not data-dependent) and loads **~2x
faster** in bulk. It was **~50% slower**, in this measurement, for
`fractal_search_trajectory`-style table-backed search latency, since the
`VEC_TOTEXT()` conversion step this repo's search compositions need to read
a native column costs more than reading plain `TEXT` directly. Not a clean
sweep either way; measure on your own workload (see `bench/README.md`'s
`vector_type_head_to_head.py` section for the full numbers and caveats).

---

## 📚 API Reference

(Detailed argument tables, defaults, and ranges are available in the
detailed per-tier references.)

**Discovery**
- `fractal_sfs_converge(vector_csv, query_csv, k, params)`: Sniper Mode convergence, or corpus top-k. → **[api-discovery.md](api-discovery.md)**
- `fractal_sfs_converge_debug(query_csv [, iterations, population_size, diffusion_factor, seed])`: The convergence trace, with no corpus. → **[api-discovery.md](api-discovery.md)**
- `fractal_search_explore(corpus, query, params)`: Scout Mode diverse exploration. → **[api-discovery.md](api-discovery.md)**
- `fractal_search_telemetry(table, col, query, k, OUT result)`: Ground-truth row retrieval. → **[api-discovery.md](api-discovery.md)**

**Cognition**
- `fractal_reason(session_id, query [, context])`: LLM dispatch. → **[api-cognition.md](api-cognition.md)**
- `fractal_embed(session_id, input)`: Semantic vector generation. → **[api-cognition.md](api-cognition.md)**
- `fractal_text_to_sql(question, table_names, OUT sql, OUT err)`: Safe SQL generation. → **[api-cognition.md](api-cognition.md)**

**Agency**
- `fractal_agent_data_analyst(...)`: NL question over tables + reasoned summary. → **[api-agency.md](api-agency.md)**
- `fractal_agent_route_task(...)`: Sub-agent dispatch. → **[api-agency.md](api-agency.md)**
- `fractal_agent_regime_triage(...)` / `_anomaly_triage(...)`: Drift/regime detection. → **[api-agency.md](api-agency.md)**
- `fractal_agent_recommend_diverse(...)` / `_recall_hybrid(...)`: Diverse/cohort-restricted retrieval. → **[api-agency.md](api-agency.md)**
- 10 more, full list → **[api-agency.md](api-agency.md#which-agent-should-i-use)**

**Analytics**
- `fractal_dimension_dfa(series)`: DFA scaling exponent. → **[api-analytics.md](api-analytics.md)**
- `fractal_dimension_boxcount(points, dim)`: Box-counting dimension. → **[api-analytics.md](api-analytics.md)**
- `fractal_dimension_drift(series, win)`: Regime change detection. → **[api-analytics.md](api-analytics.md)**
- `fractal_optimize_portfolio(...)`: Cardinality-constrained optimization. → **[api-analytics.md](api-analytics.md)**
- `fractal_vascular_network(...)`: Vessel tortuosity/density. → **[api-analytics.md](api-analytics.md)**
- `fractal_cortical_folding(...)`: Gyrification Index. → **[api-analytics.md](api-analytics.md)**
- `fractal_nerve_plexus_metric(...)`: Fiber plexus density. → **[api-analytics.md](api-analytics.md)**
- `fractal_morphological_complexity(...)`: Mask complexity. → **[api-analytics.md](api-analytics.md)**
