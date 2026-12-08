<p align="center">
  <img src="../FractalSQLforMariaDB.jpg" alt="FractalSQL for MariaDB" width="720">
</p>

# Production-Safe Text-to-SQL

`fractal_text_to_sql` is a stored procedure built on the **Cognition Tier**. It transforms natural-language questions into mechanically validated SQL statements, providing a safe bridge between intent and execution.

Unlike naive LLM-to-SQL wrappers, FractalSQL treats SQL generation as a **hard-constrained engineering problem**, not a probabilistic one. It employs a multi-stage validation pipeline to ensure that every returned statement is syntactically correct and policy-compliant before it ever reaches your application.

**A note on the call shape**: this is a `CALL`-able stored procedure with `OUT` parameters, not a function you `SELECT`. MariaDB's C UDF ABI gives C code no way to run SQL against the calling session, so the orchestration (GENERATE, then ALLOWLIST, then EXPLAIN-equivalent, then RETURN) lives in SQL/PSM (`sql/install_udf.sql`) calling out to a handful of C primitives.

---

## Quick Start

By default, `fractal_text_to_sql` auto-discovers every table visible to the calling session (pass `NULL` for the table list). That's the simplest, most effective default for most use cases.

```sql
CALL fractal_text_to_sql('How many orders does customer ''acme'' have?', NULL, @sql, @err);
SELECT @sql, @err;
--  @sql: SELECT COUNT(*) FROM orders WHERE customer_id =
--          (SELECT id FROM customers WHERE name = 'acme')
--  @err: NULL
```

### Scoping the Context
For large schemas, narrow the schema context sent to the LLM by passing an explicit JSON array of table names. This reduces token cost, minimizes noise, and keeps unrelated metadata out of the prompt entirely.

```sql
CALL fractal_text_to_sql(
    'How many orders does customer ''acme'' have?',
    '["orders", "customers"]',
    @sql, @err
);
SELECT @sql, @err;
```

`out_sql` is `NULL` when the pipeline could not produce an approved statement. Always check `out_err` in that case; it carries the specific rejection reason from whichever stage failed on the last attempt.

---

## The Safety Pipeline: How it Works

```
GENERATE ──▶ ALLOWLIST ──▶ STORED FUNCTIONS ──▶ [REVIEW, optional] ──▶ EXPLAIN-equivalent ──▶ RETURN
   ▲                                                                             │
   └──────────────────────── retry, with the specific failure fed back ──────────┘
```

1. **GENERATE**: `fractal_t2s_generate(session_id, prompt, schema_context, system_tag)` sends the question plus a schema description (from `fractal_schema_context()`) to the configured LLM. Sets the reasoning plugin's response mode to fenced-code extraction internally, so the model's ```` ```sql ... ``` ```` block is pulled out automatically, with no separate config step.
2. **ALLOWLIST**: `fractal_t2s_check_allowlist(sql)` runs a hand-written lexical scanner (`src/fractalsql_textsql.c`) over the candidate. It rejects multiple statements, disallowed statement types (anything but `SELECT`, or `SELECT`/`INSERT`/`UPDATE` if `FRACTALSQL_TEXT_TO_SQL_ALLOWED_STATEMENTS=select_insert_update` in the environment, or better `t2s_allowed_statements = select_insert_update` in `fractalsqld.conf` -- see [Configuration](#configuration) below), and `INTO OUTFILE`/`INTO DUMPFILE` (a MariaDB-dialect filesystem-write hazard). **MariaDB-specific note**: MariaDB's `WITH` clause is SELECT-only at the CTE-body level (`WITH d AS (DELETE FROM t ...) SELECT ...` is not even valid MariaDB syntax), so the "data-modifying CTE hidden behind a top-level SELECT" attack class is structurally impossible here. A CTE feeding a top-level DML statement (`WITH cte AS (SELECT ...) DELETE FROM t WHERE id IN (SELECT id FROM cte)`) is still caught, just via a shallower mechanism: the scanner classifies the statement by its actual leading keyword *after* skipping past the CTE definitions, not by a real parse tree. See `fractalsql_textsql.c`'s own header comment for the full account.
3. **STORED FUNCTIONS**: `fractal_t2s_check_routines` (a procedure, so that it can ask the server what each name is) refuses a candidate that calls a stored function, directly or through a view, unless you listed it in `t2s_allowed_routines`. See [Stored functions in generated SQL](#stored-functions-in-generated-sql).
4. **REVIEW** *(optional, default off)*: `fractal_t2s_review(session_id, question, candidate_sql)`, a second LLM call that critiques the candidate against the original question. Enable with `t2s_use_review = 1` in `fractalsqld.conf` (preferred) or `FRACTALSQL_TEXT_TO_SQL_USE_REVIEW=1` in the environment. Returns `NULL` on PASS, or the model's rejection text on FAIL, the same NULL-means-pass convention as the allowlist. The question and the candidate both reach the model in full — the review prompt is sized from its two inputs, never cut short — so a long question is reviewed as it was asked, and the PASS/FAIL verdict is about that question and not about a truncated one.
5. **EXPLAIN-equivalent**: the candidate is `PREPARE`d (not executed) inside the procedure. MariaDB's `PREPARE` mechanically catches malformed SQL and unknown-column errors the same way EXPLAIN would, without running the statement, caught via a `DECLARE CONTINUE HANDLER FOR SQLEXCEPTION` so a bad candidate never aborts the caller's session.
6. **RETURN or RETRY**: on success, `out_sql` is set and the loop ends. On failure at any stage, the rejection reason is fed back into the next attempt's prompt as explicit correction feedback, up to `t2s_max_attempts` in `fractalsqld.conf` (`FRACTALSQL_TEXT_TO_SQL_MAX_ATTEMPTS` in the environment) capped at `10`, default `2`.

### Building on `PREPARE`, no rollback needed
MariaDB's `PREPARE`/`DEALLOCATE PREPARE` never executes the candidate at all, so there is nothing to roll back: even a late-stage failure leaves your session's transaction state untouched. The "never touches your session's transaction state" guarantee comes structurally, not from wrapping the check in a subtransaction.

---

## `fractal_schema_context(table_names, out_context)`

Builds the plain-text schema description used as the LLM's context. Call it directly to audit exactly what the model sees.

```sql
CALL fractal_schema_context('["orders", "customers"]', @ctx);
SELECT @ctx;
-- Table: customers
--   Columns: id BIGINT PK, name VARCHAR(100) NOT NULL  -- Customer full name
-- Table: orders
--   Columns: id BIGINT PK, customer_id BIGINT NOT NULL
--   Foreign keys: orders.customer_id -> customers.id
```

Table and column `COMMENT`s (if set) are included in the description, a cheap way to give the model real semantic hints without touching the prompt text itself.

**Sovereignty note**: pass `NULL` for `table_names` and auto-discovery pulls every table visible to the connection (via `INFORMATION_SCHEMA`, `SQL SECURITY INVOKER`, so it only sees what the calling session's own privileges allow). If your schema contains sensitive metadata (e.g. a `payroll_secrets` table), pass an explicit table list to keep that metadata inside your database boundary. `table_names` is capped at 512 entries; `fractal_schema_context` `SIGNAL`s a clean error past that, rather than silently truncating.

---

## Configuration & Security

### Configuration

The preferred source for these settings is the daemon's conf file (`fractalsqld.conf`), which reloads live: change a value, run `fsqlctl reload`, and the pipeline uses it from its next call (`mariadbd` untouched). There is no sysvar or `SET GLOBAL` equivalent, so none of these is ever set from SQL. The text-to-sql tier receives conf values directly, the same as every other tier. The **process environment variables** in the table's fallback column remain for keys the conf leaves out, read once by `fractalsqld` (the daemon the text-to-sql functions run in, not `mariadbd`) at startup and cached for that process's lifetime; changing one still means exporting a new value and **restarting `fractalsqld`**.

| `fractalsqld.conf` key (preferred) | Environment fallback | Default | Notes |
| --- | --- | --- | --- |
| `t2s_max_attempts` | `FRACTALSQL_TEXT_TO_SQL_MAX_ATTEMPTS` | `2` | Shared retry budget across GENERATE/ALLOWLIST/REVIEW/EXPLAIN rejections, must be an integer in `[1, 10]`. |
| `t2s_allowed_statements` | `FRACTALSQL_TEXT_TO_SQL_ALLOWED_STATEMENTS` | `select` | Exactly `select` or `select_insert_update` (writes; see **Secure it** below). |
| `auto_execute` | `FRACTALSQL_AUTO_EXECUTE` | `on` | Exactly `off`, `on` or `strict`; see **Running generated SQL** below. |
| `t2s_allowed_routines` | none | empty | The stored functions generated SQL may call, as `database.function` entries separated by commas; see **Stored functions in generated SQL** below. |
| `t2s_use_review` | `FRACTALSQL_TEXT_TO_SQL_USE_REVIEW` | off | Any non-empty value except `0` enables. Higher accuracy at the cost of latency. |

Reload validation here is loud and named: a value outside the range above refuses startup and reload with the key and the expected range in the daemon log (e.g. `t2s_max_attempts` outside `[1,10]`, `t2s_allowed_statements` spelled anything other than the two exact names above, a non-numeric `t2s_max_attempts`, an empty string value). An unknown conf key is WARN-logged and ignored -- a typo'd key name never silently orphans the value you meant to set. The environment fallback keeps its legacy behavior instead: values outside `[1,10]` are silently clamped, not refused.

`fractal_t2s_config()` (0-arg UDF) reports the resolved values back as JSON, e.g. `{"max_attempts":2,"allowed_statements":"select","use_review":false}`, useful for confirming what a running server's text-to-sql tier is actually using, without needing shell access to it.

### Secure it: Authorization vs. Correctness
Treat this pipeline as a *correctness* aid, not an *authorization* mechanism. The allowlist and `PREPARE` checks catch shape problems, but they do not replace MariaDB grants.

To secure your Text-to-SQL implementation:
1. **Dedicated account**: create a restricted MariaDB user with `SELECT` grants only on the tables the use case needs. If generated SQL should be able to use a view, grant `SHOW VIEW` on it as well (see [Stored functions in generated SQL](#stored-functions-in-generated-sql)).
2. **Execute as that account**: run the *returned* SQL as that restricted user, not as `root` or a DBA account.
3. **No Row-Level Security**: MariaDB has no native row-level security mechanism. If you need row-level filtering, it has to live in the SQL itself (a `WHERE` clause the application adds, a view) or an application-layer check on the result.

---

### Running generated SQL

`fractal_sql_agent` and `fractal_agent_data_analyst` run a validated statement only when the caller asks for it. The operator setting `auto_execute` in `fractalsqld.conf` decides what such a request may do:

| Value | A call that asks for execution |
| --- | --- |
| `off` | Refused before the model is called: `execution is disabled`. |
| `on` (default) | The statement is validated, then run. |
| `strict` | As `on`, and a statement that names a function that calls the model (`fractal_reason`, `fractal_embed`) is returned to the model for another attempt (`validation_failed` if every attempt does it). As with the other function checks, calls made inside a stored function you listed in `t2s_allowed_routines` are not seen. |

A call that does not ask for execution behaves the same in all three: the statement is validated, returned and not run. Your own SQL, `fractal_text_to_sql` and the agents' own model calls are not affected.

### What generated SQL may not do

A statement the model wrote may read, and with `select_insert_update` it may also insert and update. In both modes it is refused when it calls, by name, a function that changes FractalSQL's state (settings, session state, diversification, indexes, vectorizers, the feature store, the audit ledger, the agents) or a server function that reaches outside the query, such as `LOAD_FILE`, `SLEEP` or the lock functions.

This check reads the statement itself and does not look inside your own stored functions. Generated SQL cannot call those unless you list them, as described next.

#### Stored functions in generated SQL

Generated SQL may call a stored function only when the operator has listed it in `fractalsqld.conf`:

```ini
t2s_allowed_routines = sales.net_price, sales.fiscal_quarter
```

Run `fsqlctl reload` to apply a change.

- **Default.** The list is empty: generated SQL cannot call any stored function.
- **Entries.** Each is `database.function`, separated by commas. The database name must match exactly, and the statement must write it the same way; function names are not case-sensitive, as everywhere in MariaDB. There are no wildcards. A name may hold letters, digits, `_`, `$` and non-ASCII characters, so a function whose name needs back-ticks for any other reason cannot be listed. The setting is one line of up to 4095 bytes.
- **Who can change it.** The operator, in the daemon's configuration file. `fractal_config_set` and the MCP server's configuration tools refuse it. `fractal_config_get('t2s_allowed_routines', CONNECTION_ID())` reports the list in force.
- **Views.** A view is followed, through any number of nested views, to the functions it calls, and each of those must be listed. The definition has to be readable to check it: an account without `SHOW VIEW` on a view cannot use that view in generated SQL.
- **Packaged functions** are always refused.
- **Unqualified names** in a generated statement are resolved in the database where the FractalSQL procedures are installed, which is where `fractal_sql_agent` runs the statement.
- **Not subject to the list.** MariaDB's built-in functions, loadable functions installed with `CREATE FUNCTION ... SONAME`, the SQL you write yourself, and the agents' own procedures.

A refused statement is not run. The reason goes back to the model for another attempt, and if every attempt is refused you get it as the error, for example:

```
statement calls the stored function sales.apply_discount, which is not listed in t2s_allowed_routines
statement calls the stored function sales.apply_discount through the view sales.order_totals, which is not listed in t2s_allowed_routines
the definition of the view sales.order_totals cannot be read (the account needs SHOW VIEW on it), so the functions it calls cannot be checked
```

A statement with more than 1000 distinct names, one that reaches more than 100 views, or a view whose definition is too large to examine is refused for the same reason: it cannot be checked completely.

**When you upgrade**: generated queries that call your stored functions, or read views that do, are refused until you list those functions.

**What the list does not cover.** Listing a function trusts everything it does, including what it calls in turn. Loadable functions from other products are not checked, and neither are triggers that a generated `INSERT` or `UPDATE` fires. Keep the account that runs the agent limited to what it needs.

When `fractal_sql_agent` runs a write under autocommit it uses its own transaction; inside your transaction it uses a savepoint and leaves committing to you.

## Validation & Testing

- **Fuzz Testing**: `tests/test_text_to_sql_fuzz.py` drives `fractal_t2s_check_allowlist` and the GENERATE round trip through stacked statements, bare DDL, disallowed statement types, a CTE feeding a top-level DELETE, `INTO OUTFILE`/`DUMPFILE`, and a malformed `WITH` clause, plus two positive controls.
- **Shadow Testing**: `tests/test_text_to_sql_shadow.py` runs a hard multi-constraint question against a real configured model and diffs the executed result against ground truth computed directly in SQL. One model per run: to compare models, change `reasoning_model` in `fractalsqld.conf`, run `fsqlctl reload` between runs (no restart needed anymore), and re-run it.
- **Schema Context**: `tests/test_text_to_sql_schema_context.py` covers table names, comments, foreign keys, filtered vs. all-tables mode, and the clean-`SIGNAL` path for a nonexistent table.
- **Smoke**: `tests/test_text_to_sql_smoke.py` is the fast "is anything on fire" gate, deliberately not a correctness check (works against `scripts/ci/mock_llm.py`'s fixed reply too, with no real model attached).
- **Memory-safety fuzzing of the reasoning-plugin ABI**: `tests/evil_nonterminating_plugin.c`, an adversarial C plugin that hands back a deliberately non-NUL-terminated response, is driven against all three call sites that read a plugin response (`fractal_text_to_sql`, bare `fractal_reason()`, `fractal_t2s_review()`), with a full cluster restart (daemon + server) before each site since `call_count` state is process-wide in `fractalsqld`, where the plugin loads, rather than per-backend.

---

## Known Limitations

- **Distinct-value sampling**: the current version does not sample enum-like columns (e.g. `'Completed'` vs `'completed'`) to help the model with value normalization.
- **Table ranking**: for very large schemas, all visible tables are described linearly; a `fractal_sfs_converge`-based relevance ranking to subset which tables get described is not implemented.
- **Schema caps**: `fractal_schema_context()` caps an explicit `table_names` list at 512 entries.
