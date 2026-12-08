/* src/fractalsql_textsql.c
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: 2026 Daniel Gardiner d/b/a FractalSQLabs
 *
 * Text-to-SQL C UDF layer: fractal_t2s_generate, fractal_t2s_review,
 * fractal_t2s_check_allowlist, and fractal_t2s_config.
 *
 * Architecture note: validating and running a generated SQL candidate
 * (EXPLAIN, catalog introspection) needs to run under the calling
 * role's own privileges. Plain MariaDB UDFs have no way to do that: the
 * UDF ABI (UDF_INIT/UDF_ARGS) gives a C function no handle back to
 * the connection that called it, so it cannot run SQL against that
 * session at all.
 *
 * fractal_text_to_sql and fractal_schema_context are therefore
 * implemented as SQL SECURITY INVOKER stored procedures
 * (sql/install_udf.sql), not C UDFs. They are called via CALL, not
 * SELECT, which is a deliberate departure from every other function
 * in this repo. SQL SECURITY INVOKER makes their PREPARE/EXPLAIN and
 * information_schema queries run under the calling user's own grants.
 * The alternative, a C UDF opening a second, separately credentialed
 * loopback connection back to the server, would run those queries
 * under a different set of grants than the caller's own: a
 * privilege-model mismatch for a feature whose entire point is being
 * safety-gated.
 *
 * This file supplies the pieces that genuinely need C: the LLM
 * dispatch itself (fractal_t2s_generate, fractal_t2s_review) and pure
 * text/lexical validation with no database access
 * (fractal_t2s_check_allowlist). The orchestrating retry loop, the
 * EXPLAIN-equivalent mechanical check (PREPARE/DEALLOCATE PREPARE;
 * see the stored procedure's own comment for why PREPARE-only, never
 * EXECUTE), and all information_schema introspection live in SQL/PSM
 * in sql/install_udf.sql, where they naturally inherit the caller's
 * privileges for free.
 *
 * Configuration lives with the fractalsqld daemon: its config file
 * (fractalsqld.conf) is the preferred source per key, pushed in live
 * via fractalsql_textsql_apply_provider (see fractalsql_provider.h;
 * `fsqlctl reload` applies a change, and a key removed from the file
 * reverts to the boot-environment fallback). That fallback is read
 * once from the daemon's own process environment for the legacy
 * variable names below (see fractalsql_cognition.c's file header for
 * why this surface never became a my.cnf sysvar):
 *   FRACTALSQL_TEXT_TO_SQL_MAX_ATTEMPTS        int, default 2
 *   FRACTALSQL_TEXT_TO_SQL_ALLOWED_STATEMENTS  "select" (default) |
 *                                               "select_insert_update"
 *   FRACTALSQL_TEXT_TO_SQL_USE_REVIEW          "1" to enable, default off
 * fractal_t2s_config() exposes the effective values as one JSON object
 * so the orchestrating stored procedure, which runs inside MariaDB and
 * has no builtin to read the daemon's process environment, can read
 * them once per CALL.
 *
 * Plain MariaDB UDFs have no backend parser to call into for a real
 * parse-tree inspection (see the architecture note above), so
 * fractal_t2s_check_allowlist below is a hand-written,
 * quote/comment/paren-aware lexical scanner. It classifies the
 * statement's leading keyword (skipping past any WITH-clause CTE
 * definitions first), rejects more than one top-level statement, and
 * rejects a disallowed statement type. Two things this needed to get
 * right, verified against MariaDB's own grammar:
 *
 *   1. MariaDB's WITH clause is SELECT-only at the CTE-body level.
 *      "WITH d AS (DELETE FROM t ...) SELECT ..." is not valid
 *      MariaDB syntax (a CTE body must be a query, not a DML
 *      statement), so a data-modifying CTE hiding behind a top-level
 *      SELECT is not a hazard this scanner needs to guard against.
 *      (A CTE can still feed a top-level DML statement, e.g. "WITH
 *      cte AS (SELECT ...) DELETE FROM t WHERE id IN (SELECT id FROM
 *      cte)". That is exactly what the WITH-clause skip below is for:
 *      finding the real leading keyword after the CTE definitions,
 *      which in that example is DELETE and gets correctly rejected in
 *      "select" mode.)
 *   2. "SELECT ... INTO OUTFILE/DUMPFILE" is syntactically a SELECT
 *      (it passes any leading-keyword classification as read-only)
 *      but writes arbitrary content to the filesystem under the
 *      MariaDB server's privileges. It is rejected unconditionally, in
 *      every allowed_statements mode, by a whole-statement scan for
 *      INTO OUTFILE/DUMPFILE.
 *
 * Known limitation, documented rather than silently ignored: this
 * scanner assumes the default sql_mode (backslash escapes on) when
 * skipping quoted strings. Under NO_BACKSLASH_ESCAPES it may mis-scan
 * a quoted literal containing a trailing backslash. The failure
 * direction is always toward over-rejecting (treating well-formed SQL
 * as ambiguous and asking the GENERATE step to retry), never toward
 * missing a real statement-shape violation, so this is an
 * availability cost, not a safety gap.
 */

#include <mysql.h>

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define strcasecmp _stricmp
#else
#include <strings.h>
#endif

#include "fractalsql.h"          /* FSQL_OK, fsql_last_error */
#include "fractalsql_sql.h"      /* fsql_ctx, fsql_dispatch_ai, fsql_load_reasoning */
#include "fractalsql_enterprise.h" /* fractal_plugin_verify */
#include "fractalsql_session.h"  /* fractal_session_acquire_reason/_t2s, ... */
#include "fractalsql_provider.h"     /* fractalsql_textsql_{check,apply}_provider */
#include "fractalsql_config.h"       /* the per-session configuration overlay */
#include "fractalsql_msvc_compat.h"  /* setenv/unsetenv on MSVC */

#if defined(_WIN32) || defined(__CYGWIN__)
#  include <Windows.h>
#  define FRACTAL_EXPORT __declspec(dllexport)
#else
#  include <pthread.h>
#  define FRACTAL_EXPORT
#endif

/* Same stderr-mirroring SFS_INIT_ERROR as fractalsql_cognition.c
 * (duplicated per translation unit by this repo's established
 * precedent): on the UDF runtime path the formatted buffer would
 * otherwise be dropped, surfacing failures as bare NULLs. */
#define SFS_INIT_ERROR(msg, ...)                                              \
    do {                                                                      \
        snprintf((msg), MYSQL_ERRMSG_SIZE, __VA_ARGS__);                      \
        fprintf(stderr, "fractalsql: %s\n", (msg));                           \
    } while (0)

/* The reasoning plugin's own diagnostic string is UNBOUNDED: a failed
 * HTTP round trip can echo a whole response body back into it. The
 * error buffer is MYSQL_ERRMSG_SIZE (512) bytes, so a plain snprintf
 * cuts the message at an arbitrary byte with nothing to say so, and the
 * cut can land mid-UTF-8 or mid-URL -- a half line in the log reads
 * as a whole one. The unbounded operand is therefore shortened HERE,
 * with an explicit marker, before the fixed text is formatted around
 * it. Same rule as fractalsql_cognition.c's sfs_detail_bounded, which
 * this file's copy follows (duplicated per translation unit by this
 * repo's established precedent). */
#define T2S_DETAIL_MAX 256
#define T2S_DETAIL_MARK "...[truncated]"

/* Copies `detail` into `out` (capacity `cap`), cut at a UTF-8 scalar
 * boundary and marked when it does not fit. */
static void
t2s_detail_bounded(const char *detail, char *out, size_t cap)
{
    size_t len = strlen(detail);
    if (len + 1 <= cap) { memcpy(out, detail, len + 1); return; }
    {
        size_t mark = sizeof T2S_DETAIL_MARK - 1;
        size_t keep = cap - 1 - mark;      /* room for the marker + NUL */
        if (keep > len) keep = len;
        /* Never cut inside a UTF-8 sequence. */
        while (keep > 0 && ((unsigned char) detail[keep] & 0xC0) == 0x80)
            keep--;
        memcpy(out, detail, keep);
        memcpy(out + keep, T2S_DETAIL_MARK, mark + 1);
    }
}

/* Same DoS-guard reasoning as fractalsql_cognition.c's
 * FRACTAL_COGNITION_MAX_INPUT_BYTES: caller-controlled text drives
 * both an allocation and an outbound HTTP request body. */
#define FRACTAL_T2S_MAX_INPUT_BYTES ((unsigned long) 4u * 1024u * 1024u) /* 4 MiB */
#define FRACTAL_T2S_MAX_SQL_BYTES   ((unsigned long) 256u * 1024u)       /* 256 KiB, sized for a single generated statement */

/* Same bound/rationale as fractalsql_cognition.c's
 * FRACTAL_MAX_AI_RESPONSE_BYTES. */
#define FRACTAL_MAX_AI_RESPONSE_BYTES ((size_t) 16u * 1024u * 1024u) /* 16 MiB */

/* ------------------------------------------------------------------ */
/* Growable output buffer. Duplicated per translation unit, following  */
/* this repo's established precedent (see fractalsql_cognition.c's    */
/* identical comment on str_out_ctx).                                  */
/* ------------------------------------------------------------------ */
typedef struct str_out_ctx {
    char  *buf;
    size_t cap;
} str_out_ctx;

static bool
str_out_ensure(str_out_ctx *so, size_t need)
{
    size_t ncap;
    char  *nb;
    if (need <= so->cap) return true;
    ncap = so->cap ? so->cap : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) { ncap = need; break; }   /* the doubling must not wrap */
        ncap *= 2;
    }
    nb = realloc(so->buf, ncap);
    if (nb == NULL) return false;
    so->buf = nb; so->cap = ncap;
    return true;
}

static bool
str_out_generic_init(UDF_INIT *initid, char *message, unsigned long max_length)
{
    str_out_ctx *so = calloc(1, sizeof(*so));
    if (so == NULL) {
        SFS_INIT_ERROR(message, "fractal_t2s: out of memory");
        return true;
    }
    initid->ptr        = (char *) so;
    initid->maybe_null = 1;
    initid->max_length = max_length;
    return false;
}

static void
str_out_generic_deinit(UDF_INIT *initid)
{
    str_out_ctx *so = (str_out_ctx *) initid->ptr;
    if (so == NULL) return;
    free(so->buf);
    free(so);
    initid->ptr = NULL;
}

static char *
str_out_set(str_out_ctx *so, const char *text, size_t len, unsigned long *out_len)
{
    if (!str_out_ensure(so, len + 1)) return NULL;
    memcpy(so->buf, text, len);
    so->buf[len] = '\0';
    *out_len = (unsigned long) len;
    return so->buf;
}

/* ------------------------------------------------------------------ */
/* Portable lock and once-init shim. See fractalsql_session.c's        */
/* identical comment; duplicated per translation unit by this repo's   */
/* established precedent rather than shared.                           */
/* ------------------------------------------------------------------ */
#if defined(_WIN32)
static CRITICAL_SECTION g_load_lock;
static INIT_ONCE        g_lock_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK
init_load_lock_once(PINIT_ONCE ip, PVOID param, PVOID *ctx)
{
    (void) ip; (void) param; (void) ctx;
    InitializeCriticalSection(&g_load_lock);
    return TRUE;
}
static void load_lock(void)
{
    InitOnceExecuteOnce(&g_lock_once, init_load_lock_once, NULL, NULL);
    EnterCriticalSection(&g_load_lock);
}
static void load_unlock(void) { LeaveCriticalSection(&g_load_lock); }
#else
static pthread_mutex_t g_load_lock = PTHREAD_MUTEX_INITIALIZER;
static void load_lock(void)   { pthread_mutex_lock(&g_load_lock); }
static void load_unlock(void) { pthread_mutex_unlock(&g_load_lock); }
#endif

/* ------------------------------------------------------------------ */
/* Provider config. Per key, in priority order (fractalsql_provider.h */
/* for the rule): (1) fractalsqld.conf -- the daemon pushes values in */
/* via fractalsql_textsql_apply_provider(), under our load lock;      */
/* (2) the process environment -- the boot fallback, captured once;   */
/* (3) unset/default.                                                 */
/*                                                                    */
/* Unlike fractalsql_cognition.c, the environment fallback here reads */
/* only the LEGACY FRACTALSQL_* names (as it always did). Reasoning   */
/* plugin path/HTTP config is shared with fractalsql_cognition.c's    */
/* vars: same plugin, same endpoint, just a third dispatch purpose.   */
/* Re-reading the environment here, rather than sharing it across     */
/* translation units, matches this repo's convention of each source   */
/* file owning its own config (see that file's own loader). With the  */
/* daemon pushing conf-file values through, both tiers now get the    */
/* same file-stored settings even though their env fallbacks read the */
/* two different name families.                                       */
/*                                                                    */
/* g_env_fb is the boot-env fallback snapshot: owned strings, captured */
/* once, never freed. g_cfg holds the EFFECTIVE values -- always its  */
/* own owned copies, never aliases of g_env_fb's, so apply's           */
/* free-and-replace can never dangle. Until the first provider apply, */
/* g_cfg is initialized once from the snapshot, byte-identical to the */
/* old env-only behavior.                                             */
/* ------------------------------------------------------------------ */
typedef struct {
    char *reasoning_plugin;
    char *http_url;
    char *http_token;
    char *http_model;
    bool  http_allow_plaintext;
    int   max_attempts;
    char  allowed_statements[24];   /* "select" | "select_insert_update" */
    bool  use_review;
    char  auto_execute[8];          /* "off" | "on" | "strict" */
    char  allowed_routines[4096];   /* "db.function, ..." that generated SQL may call; empty: none */
    char *http_think;
    char *http_think_provider;
    char *http_native_url;
    char *http_num_ctx;
} t2s_config;

static t2s_config g_cfg;     /* effective values */

/* Verify the reasoning plugin (its detached signature) before every load. */
static char g_plugin_verr[512];
static int
checked_load_reasoning(fsql_ctx *ctx)
{
    g_plugin_verr[0] = '\0';
    if (!fractal_plugin_verify(g_cfg.reasoning_plugin, g_plugin_verr, sizeof g_plugin_verr))
        return -9001;
    return fsql_load_reasoning(ctx, g_cfg.reasoning_plugin);
}
static t2s_config g_env_fb;  /* boot-env fallback snapshot */
static bool g_env_captured;  /* g_env_fb filled (under load lock) */
static bool g_cfg_initialized; /* g_cfg filled from the snapshot (until apply) */
static bool g_provider_applied; /* g_cfg last written by apply_provider */

/* The fingerprint of the bridge environment each tier's plugin instance
 * was last loaded with (see generate_env_and_reload). A changed
 * provider invalidates it: the fingerprint describes the ENVIRONMENT,
 * and a provider reload can change the plugin PATH -- the thing the
 * instance was loaded from -- without changing the environment. */
static uint64_t g_t2s_fp = 0;
static bool     g_t2s_fp_valid = false;
static uint64_t g_review_fp = 0;
static bool     g_review_fp_valid = false;

/* Owned copy of an environment variable: 0 with *out set to the
 * value (NULL when the variable is unset or empty), or -1 when the
 * copy failed. The distinction is the point. A NULL that means "the
 * operator set nothing" and a NULL that means "the copy ran out of
 * memory" are different facts, and conflating them turns an
 * allocation failure into "not configured" -- which, in the boot
 * snapshot below, would be latched for the life of the process. */
static int
dup_env_into(const char *name, char **out)
{
    const char *v = getenv(name);
    *out = NULL;
    if (v == NULL || *v == '\0') return 0;
    *out = strdup(v);
    return *out ? 0 : -1;
}

/* Preferred name first, then the legacy FRACTALSQL_HTTP_* name. The
 * preferred names match the reasoning plugin's own FSQL_REASONING_HTTP_*
 * variable spellings, so the same configured names reach the plugin as
 * is. Legacy names keep existing installs working. */
static int
dup_env_pref_into(const char *preferred, const char *legacy, char **out)
{
    const char *v = getenv(preferred);
    *out = NULL;
    if (v && *v) {
        *out = strdup(v);
        return *out ? 0 : -1;
    }
    return dup_env_into(legacy, out);
}

/* strdup `s` (NULL stays NULL) into *out; 0, or -1 on allocation
 * failure. */
static int
dup_or(const char *s, char **out)
{
    if (!s) { *out = NULL; return 0; }
    *out = strdup(s);
    return *out ? 0 : -1;
}

static void
free_t2s_cfg(t2s_config *c)
{
    free(c->reasoning_plugin);
    free(c->http_url);
    free(c->http_token);
    free(c->http_model);
    free(c->http_think);
    free(c->http_think_provider);
    free(c->http_native_url);
    free(c->http_num_ctx);
    memset(c, 0, sizeof *c);
}

/* Owned duplicate of every `from` string into `to` (fixed-size fields
 * copied as-is). 0, or -1 with `to` fully freed and zeroed on failure. */
static int
dup_t2s_cfg(const t2s_config *from, t2s_config *to)
{
    int rc = 0;
    rc |= dup_or(from->reasoning_plugin,    &to->reasoning_plugin);
    rc |= dup_or(from->http_url,            &to->http_url);
    rc |= dup_or(from->http_token,          &to->http_token);
    rc |= dup_or(from->http_model,          &to->http_model);
    rc |= dup_or(from->http_think,          &to->http_think);
    rc |= dup_or(from->http_think_provider, &to->http_think_provider);
    rc |= dup_or(from->http_native_url,     &to->http_native_url);
    rc |= dup_or(from->http_num_ctx,        &to->http_num_ctx);
    to->http_allow_plaintext = from->http_allow_plaintext;
    to->max_attempts         = from->max_attempts;
    snprintf(to->allowed_statements, sizeof to->allowed_statements, "%s",
             from->allowed_statements);
    to->use_review = from->use_review;
    snprintf(to->auto_execute, sizeof to->auto_execute, "%s", from->auto_execute);
    snprintf(to->allowed_routines, sizeof to->allowed_routines, "%s", from->allowed_routines);
    if (rc != 0) {
        free_t2s_cfg(to);
        return -1;
    }
    return 0;
}

/* Called with the load lock held. Fills the boot-env fallback snapshot
 * from the process environment exactly once. A copy that FAILS leaves
 * the snapshot incomplete and g_env_captured false, so the next call
 * retries the capture instead of latching an allocation failure as a
 * permanent "the operator never set this". */
static bool
capture_t2s_env_fb(void)
{
    const char *plain, *max_att, *allowed, *review;
    int rc = 0;
    if (g_env_captured) return true;

    rc |= dup_env_into("FRACTALSQL_REASONING_PLUGIN", &g_env_fb.reasoning_plugin);
    rc |= dup_env_pref_into("FSQL_REASONING_HTTP_URL", "FRACTALSQL_HTTP_URL", &g_env_fb.http_url);
    rc |= dup_env_pref_into("FSQL_REASONING_HTTP_TOKEN", "FRACTALSQL_HTTP_TOKEN", &g_env_fb.http_token);
    rc |= dup_env_pref_into("FSQL_REASONING_HTTP_MODEL", "FRACTALSQL_HTTP_MODEL", &g_env_fb.http_model);
    plain = getenv("FSQL_REASONING_HTTP_ALLOW_PLAINTEXT");
    if (!plain || !*plain) plain = getenv("FRACTALSQL_HTTP_ALLOW_PLAINTEXT");
    g_env_fb.http_allow_plaintext = (plain && *plain && strcmp(plain, "0") != 0);
    rc |= dup_env_pref_into("FSQL_REASONING_HTTP_THINK", "FRACTALSQL_HTTP_THINK", &g_env_fb.http_think);
    rc |= dup_env_pref_into("FSQL_REASONING_HTTP_THINK_PROVIDER", "FRACTALSQL_HTTP_THINK_PROVIDER", &g_env_fb.http_think_provider);
    rc |= dup_env_pref_into("FSQL_REASONING_HTTP_NATIVE_URL", "FRACTALSQL_HTTP_NATIVE_URL", &g_env_fb.http_native_url);
    rc |= dup_env_pref_into("FSQL_REASONING_HTTP_NUM_CTX", "FRACTALSQL_HTTP_NUM_CTX", &g_env_fb.http_num_ctx);

    max_att = getenv("FRACTALSQL_TEXT_TO_SQL_MAX_ATTEMPTS");
    g_env_fb.max_attempts = 2;
    if (max_att && *max_att) {
        char *endp = NULL;
        long  v = strtol(max_att, &endp, 10);   /* no overflow UB, unlike atoi */
        if (endp != max_att && v >= 1 && v <= 10) g_env_fb.max_attempts = (int) v;
    }

    allowed = getenv("FRACTALSQL_TEXT_TO_SQL_ALLOWED_STATEMENTS");
    if (allowed && strcmp(allowed, "select_insert_update") == 0)
        snprintf(g_env_fb.allowed_statements, sizeof g_env_fb.allowed_statements, "select_insert_update");
    else
        snprintf(g_env_fb.allowed_statements, sizeof g_env_fb.allowed_statements, "select");

    {
        /* unset is "on"; a value that is none of the three fails closed */
        const char *ae = getenv("FRACTALSQL_AUTO_EXECUTE");
        const char *v = (ae == NULL || *ae == '\0' || strcmp(ae, "on") == 0) ? "on"
                      : strcmp(ae, "strict") == 0 ? "strict" : "off";
        snprintf(g_env_fb.auto_execute, sizeof g_env_fb.auto_execute, "%s", v);
    }

    review = getenv("FRACTALSQL_TEXT_TO_SQL_USE_REVIEW");
    g_env_fb.use_review = (review && *review && strcmp(review, "0") != 0);
    if (rc != 0) {
        /* Drop the partial snapshot: the next capture starts from
         * scratch, and nothing half-filled is ever published. */
        free_t2s_cfg(&g_env_fb);
        return false;
    }
    g_env_captured = true;
    return true;
}

/* Fills g_cfg from the boot-env snapshot the first time it is needed.
 * Returns false only when the environment could not be read at all
 * (an allocation failure): the caller reports that as the out-of-
 * memory it is, rather than as missing configuration. */
static bool
ensure_env_config(char *errbuf)
{
    bool ok;
    /* Under the load lock: the snapshot capture would race a concurrent
     * apply_provider, and the copies below assume both are settled. */
    load_lock();
    ok = capture_t2s_env_fb();
    if (ok && !g_provider_applied && !g_cfg_initialized) {
        /* Byte-identical to the old env-only first read. On OOM g_cfg
         * stays zeroed and the dispatch path reports missing config;
         * the next call retries this copy. */
        if (dup_t2s_cfg(&g_env_fb, &g_cfg) == 0)
            g_cfg_initialized = true;
    }
    load_unlock();
    if (!ok) {
        SFS_INIT_ERROR(errbuf,
            "fractal_textsql: out of memory reading the process environment");
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Read side for the configuration surface (fractalsql_config.h).      */
/* ------------------------------------------------------------------ */

/* The effective value of one configuration key this tier owns. Returns
 * 0 and fills `out` when the key is one this tier owns and currently
 * holds a value for, -1 otherwise. */
int
fractalsql_textsql_config_value(const char *name, char *out, size_t outcap)
{
    const char *v = NULL;
    char        numbuf[32];
    char        strbuf[24];   /* holds a COPY of g_cfg.allowed_statements */

    if (name == NULL || out == NULL || outcap == 0) return -1;
    out[0] = '\0';

    load_lock();
    if (strcmp(name, "t2s_allowed_routines") == 0) {
        /* copied under the lock, straight into the caller's buffer */
        size_t n = strlen(g_cfg.allowed_routines);
        if (n > outcap - 1) n = 0;           /* never a clipped list: a clipped name could match another */
        memcpy(out, g_cfg.allowed_routines, n);
        out[n] = '\0';
        load_unlock();
        return n ? 0 : -1;
    }
    if (strcmp(name, "t2s_max_attempts") == 0) {
        snprintf(numbuf, sizeof numbuf, "%d", g_cfg.max_attempts);
        v = numbuf;
    } else if (strcmp(name, "t2s_allowed_statements") == 0) {
        /* The value has to be COPIED under the lock, not pointed at:
         * g_cfg.allowed_statements lives inside the shared config
         * struct, and the copy below runs after the lock is dropped.
         * A concurrent apply_provider rewrites that field in place,
         * so a pointer taken here could be torn or point at a value
         * that changed mid-copy. */
        snprintf(strbuf, sizeof strbuf, "%s", g_cfg.allowed_statements);
        v = strbuf;
    } else if (strcmp(name, "auto_execute") == 0) {
        snprintf(strbuf, sizeof strbuf, "%s", g_cfg.auto_execute);
        v = strbuf;
    } else if (strcmp(name, "t2s_use_review") == 0) {
        v = g_cfg.use_review ? "1" : "0";
    }
    load_unlock();

    if (v == NULL || v[0] == '\0') return -1;
    {
        size_t n = strlen(v);
        if (n > outcap - 1) n = outcap - 1;
        memcpy(out, v, n);
        out[n] = '\0';
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* fractalsqld.conf push path (fractalsql_provider.h contract).       */
/* ------------------------------------------------------------------ */

int
fractalsql_textsql_check_provider(const struct fsq_provider_cfg *c)
{
    /* The t2s/review tiers re-load their plugin from the cleared
     * loaded-flags on the next dispatch, exactly like the cognition
     * tiers; no cross-state constrains a swap. */
    (void) c;
    return 0;
}

/* This consumer ignores the embed/RESPONSE_MODE keys (the embed tier and
 * the response-mode extractor are fractalsql_cognition.c's); every
 * otherwise-untouched field reverts to the boot-env fallback exactly
 * like a present-vs-absent key. */
int
fractalsql_textsql_apply_provider(const struct fsq_provider_cfg *c)
{
    t2s_config n;
    char *np_plugin = NULL, *nurl = NULL, *ntok = NULL, *nmodel = NULL;
    char *nthink = NULL, *nthink_provider = NULL, *nnative = NULL, *nnum_ctx = NULL;
    const char *src;

    /* We take the lock ourselves: the daemon calls this on startup and
     * on FSQ_OP_RELOAD, and the swap must be ordered against every
     * dispatch's read of g_cfg (apply_generate_env_locked et al). */
    load_lock();
    if (!capture_t2s_env_fb()) {
        /* The boot-environment fallback could not be captured, so the
         * provider's own values would be applied over a snapshot that
         * silently dropped whatever the operator set. The apply
         * refuses as a whole instead. */
        load_unlock();
        return -1;
    }

    src = (c->present & FSQL_PROV_REASONING_PLUGIN) ? c->reasoning_plugin
                                                    : g_env_fb.reasoning_plugin;
    if (dup_or(src, &np_plugin) != 0) goto oom;
    src = (c->present & FSQL_PROV_REASONING_URL) ? c->reasoning_url
                                                 : g_env_fb.http_url;
    if (dup_or(src, &nurl) != 0) goto oom;
    src = (c->present & FSQL_PROV_REASONING_TOKEN) ? c->reasoning_token
                                                   : g_env_fb.http_token;
    if (dup_or(src, &ntok) != 0) goto oom;
    src = (c->present & FSQL_PROV_REASONING_MODEL) ? c->reasoning_model
                                                   : g_env_fb.http_model;
    if (dup_or(src, &nmodel) != 0) goto oom;
    src = (c->present & FSQL_PROV_THINK) ? c->think : g_env_fb.http_think;
    if (dup_or(src, &nthink) != 0) goto oom;
    src = (c->present & FSQL_PROV_THINK_PROVIDER) ? c->think_provider
                                                  : g_env_fb.http_think_provider;
    if (dup_or(src, &nthink_provider) != 0) goto oom;
    src = (c->present & FSQL_PROV_NATIVE_URL) ? c->think_native_url
                                              : g_env_fb.http_native_url;
    if (dup_or(src, &nnative) != 0) goto oom;
    src = (c->present & FSQL_PROV_NUM_CTX) ? c->think_num_ctx_str
                                           : g_env_fb.http_num_ctx;
    if (dup_or(src, &nnum_ctx) != 0) goto oom;

    n = g_env_fb;                        /* scalars + fixed-size fields */
    n.reasoning_plugin    = np_plugin;   /* strings become the new copies */
    n.http_url            = nurl;
    n.http_token          = ntok;
    n.http_model          = nmodel;
    n.http_think          = nthink;
    n.http_think_provider = nthink_provider;
    n.http_native_url     = nnative;
    n.http_num_ctx        = nnum_ctx;
    if (c->present & FSQL_PROV_REASONING_PLAINTEXT)
        n.http_allow_plaintext = c->reasoning_allow_plaintext;
    if (c->present & FSQL_PROV_T2S_MAX_ATTEMPTS)
        n.max_attempts = (int) c->t2s_max_attempts;
    if (c->present & FSQL_PROV_T2S_ALLOWED)
        snprintf(n.allowed_statements, sizeof n.allowed_statements, "%s",
                 c->t2s_allowed_statements);
    if (c->present & FSQL_PROV_T2S_USE_REVIEW)
        n.use_review = c->t2s_use_review;
    /* absent from the conf: back to the boot environment's value */
    snprintf(n.auto_execute, sizeof n.auto_execute, "%s",
             (c->present & FSQL_PROV_AUTO_EXECUTE) ? c->auto_execute : g_env_fb.auto_execute);
    snprintf(n.allowed_routines, sizeof n.allowed_routines, "%s",
             (c->present & FSQL_PROV_T2S_ROUTINES) ? c->t2s_allowed_routines : "");

    free_t2s_cfg(&g_cfg);
    g_cfg              = n;
    g_provider_applied = true;
    g_cfg_initialized  = true;

    /* Plugin loads are never attempted here (fractalsql_provider.h): a
     * changed or failing path surfaces on the tier's next dispatch, when
     * these cleared flags force a fresh fsql_load_reasoning. The
     * fingerprints are cleared with them: a provider reload can change
     * the plugin PATH, and the fingerprint only describes the
     * environment -- a path change leaves it untouched. */
    fractal_session_forget_t2s_loaded();
    fractal_session_forget_review_loaded();
    g_t2s_fp_valid    = false;
    g_review_fp_valid = false;
    load_unlock();
    return 0;

oom:
    free(np_plugin); free(nurl); free(ntok); free(nmodel);
    free(nthink); free(nthink_provider); free(nnative); free(nnum_ctx);
    load_unlock();
    return -1;
}

/* ==================================================================== */
/* fractal_t2s_config([session_id]) -> JSON STRING                      */
/* {"max_attempts":2,"allowed_statements":"select","use_review":false}  */
/* Lets the orchestrating stored procedure (sql/install_udf.sql) read   */
/* this file's effective config once per CALL, since SQL/PSM, running    */
/* inside MariaDB, has no built-in mechanism to read the daemon's        */
/* process environment directly.                                        */
/*                                                                    */
/* With a session_id, the values the session has overridden            */
/* (fractalsql_config.h) are reported instead of the daemon-wide ones, */
/* so the procedure acts on the same attempt count and review switch    */
/* the caller's own configuration asks for. The session may only        */
/* override the two keys this function reports: t2s_max_attempts and   */
/* t2s_use_review. t2s_allowed_statements is daemon-wide only.          */
/* ==================================================================== */

FRACTAL_EXPORT bool
fractal_t2s_config_init(UDF_INIT *initid, UDF_ARGS *args, char *message)
{
    if (args->arg_count != 0 && args->arg_count != 1) {
        SFS_INIT_ERROR(message, "fractal_t2s_config([session_id]): expected 0 or 1 arguments, got %u", args->arg_count);
        return true;
    }
    if (args->arg_count == 1) args->arg_type[0] = INT_RESULT;
    return str_out_generic_init(initid, message, 256);
}

FRACTAL_EXPORT void
fractal_t2s_config_deinit(UDF_INIT *initid) { str_out_generic_deinit(initid); }

FRACTAL_EXPORT char *
fractal_t2s_config(UDF_INIT *initid, UDF_ARGS *args, char *result,
                   unsigned long *length, char *is_null, char *error)
{
    str_out_ctx *so = (str_out_ctx *) initid->ptr;
    char buf[256];
    char errbuf[MYSQL_ERRMSG_SIZE];
    int  n;
    int  max_attempts;
    bool use_review;
    char allowed[64];
    (void) result;

    if (!ensure_env_config(errbuf)) { *error = 1; return NULL; }

    load_lock();
    max_attempts = g_cfg.max_attempts;
    use_review   = g_cfg.use_review;
    snprintf(allowed, sizeof allowed, "%s", g_cfg.allowed_statements);
    load_unlock();

    /* The session's own overrides win over the daemon-wide values for
     * the two keys a session is allowed to change here. */
    if (args->arg_count == 1 && args->args[0] != NULL) {
        unsigned long long sid =
            (unsigned long long) *(long long *) args->args[0];
        long v = 0;
        if (fractal_config_lookup_long(sid, "t2s_max_attempts", &v) && v >= 1)
            max_attempts = (int) v;
        if (fractal_config_lookup_str(sid, "t2s_use_review", buf, sizeof buf)) {
            if (strcmp(buf, "1") == 0 || strcmp(buf, "true") == 0 ||
                strcmp(buf, "on") == 0 || strcmp(buf, "yes") == 0)
                use_review = true;
            else
                use_review = false;
        }
    }

    n = snprintf(buf, sizeof buf,
                 "{\"max_attempts\":%d,\"allowed_statements\":\"%s\",\"use_review\":%s}",
                 max_attempts, allowed,
                 use_review ? "true" : "false");
    if (n < 0 || (size_t) n >= sizeof buf) { *error = 1; return NULL; }

    char *s = str_out_set(so, buf, (size_t) n, length);
    if (s == NULL) { *error = 1; return NULL; }
    *is_null = 0;
    return s;
}

/* ==================================================================== */
/* Reasoning ctx bridge. See fractalsql_cognition.c's file header for   */
/* the full setenv() race rationale; this is the same pattern for a     */
/* third dispatch purpose (GENERATE, RESPONSE_MODE=code).               */
/* ==================================================================== */

/* "generate" mode: chat completions, RESPONSE_MODE=code so the
 * plugin's fenced-block extraction pulls the SQL out of the model's
 * ```sql ... ``` response. system_tag is caller-supplied (the
 * orchestrating procedure derives it from VERSION(), e.g.
 * "mariadb1011") rather than computed here, since a plain UDF has no
 * access to the connected server's version the way a live SQL
 * session does. Caller MUST hold g_load_lock. */
static void
apply_generate_env_locked(const char *system_tag)
{
    /* Same key-removal contract as apply_reason_env_locked (cognition):
     * an absent g_cfg field is cleared, not left at its last applied
     * value, so removing a conf key reverts that setting live. */
    if (g_cfg.http_url)
        setenv("FSQL_REASONING_HTTP_URL", g_cfg.http_url, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_URL");
    if (g_cfg.http_token)
        setenv("FSQL_REASONING_HTTP_TOKEN", g_cfg.http_token, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_TOKEN");
    if (g_cfg.http_model)
        setenv("FSQL_REASONING_HTTP_MODEL", g_cfg.http_model, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_MODEL");
    if (g_cfg.http_allow_plaintext)
        setenv("FSQL_REASONING_HTTP_ALLOW_PLAINTEXT", "1", 1);
    else
        unsetenv("FSQL_REASONING_HTTP_ALLOW_PLAINTEXT");
    if (g_cfg.http_think)
        setenv("FSQL_REASONING_HTTP_THINK", g_cfg.http_think, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_THINK");
    if (g_cfg.http_think_provider)
        setenv("FSQL_REASONING_HTTP_THINK_PROVIDER", g_cfg.http_think_provider, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_THINK_PROVIDER");
    if (g_cfg.http_native_url)
        setenv("FSQL_REASONING_HTTP_NATIVE_URL", g_cfg.http_native_url, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_NATIVE_URL");
    if (g_cfg.http_num_ctx)
        setenv("FSQL_REASONING_HTTP_NUM_CTX", g_cfg.http_num_ctx, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_NUM_CTX");
    unsetenv("FSQL_REASONING_HTTP_MODE");
    setenv("FSQL_REASONING_HTTP_RESPONSE_MODE", "code", 1);
    if (system_tag && *system_tag)
        setenv("FSQL_REASONING_HTTP_SYSTEM_TAG", system_tag, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_SYSTEM_TAG");
}

/* "review" mode: plain chat, its own ctx slot (review_ctx, acquired via
 * fractal_session_acquire_review -- NOT reason_ctx). RESPONSE_MODE is
 * hardcoded unset here, always, regardless of what an operator has set
 * FSQL_REASONING_HTTP_RESPONSE_MODE to for fractal_reason(): RESPONSE_MODE
 * is read once at plugin-load time and baked into a ctx for its whole
 * lifetime (no per-dispatch override in the reasoning-http plugin's ABI),
 * so if review shared reason_ctx, the operator's own fractal_reason()
 * setting would silently apply to review too -- a code-mode extractor
 * could pull a quoted SQL fragment out of review's PASS/FAIL explanation
 * instead of the verdict text, and a json-mode extractor would almost
 * never produce a response starting with "PASS"/"FAIL" at all, since the
 * fractal_t2s_review UDF's parser hardcodes that check. RESPONSE_MODE is
 * fractal_reason()'s own opt-in lever, not review's. Caller MUST hold
 * g_load_lock. */
static void
apply_review_env_locked(void)
{
    /* Same key-removal contract as the reason/generate applies. */
    if (g_cfg.http_url)
        setenv("FSQL_REASONING_HTTP_URL", g_cfg.http_url, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_URL");
    if (g_cfg.http_token)
        setenv("FSQL_REASONING_HTTP_TOKEN", g_cfg.http_token, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_TOKEN");
    if (g_cfg.http_model)
        setenv("FSQL_REASONING_HTTP_MODEL", g_cfg.http_model, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_MODEL");
    if (g_cfg.http_allow_plaintext)
        setenv("FSQL_REASONING_HTTP_ALLOW_PLAINTEXT", "1", 1);
    else
        unsetenv("FSQL_REASONING_HTTP_ALLOW_PLAINTEXT");
    if (g_cfg.http_think)
        setenv("FSQL_REASONING_HTTP_THINK", g_cfg.http_think, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_THINK");
    if (g_cfg.http_think_provider)
        setenv("FSQL_REASONING_HTTP_THINK_PROVIDER", g_cfg.http_think_provider, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_THINK_PROVIDER");
    if (g_cfg.http_native_url)
        setenv("FSQL_REASONING_HTTP_NATIVE_URL", g_cfg.http_native_url, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_NATIVE_URL");
    if (g_cfg.http_num_ctx)
        setenv("FSQL_REASONING_HTTP_NUM_CTX", g_cfg.http_num_ctx, 1);
    else
        unsetenv("FSQL_REASONING_HTTP_NUM_CTX");
    unsetenv("FSQL_REASONING_HTTP_MODE");
    unsetenv("FSQL_REASONING_HTTP_RESPONSE_MODE");
    unsetenv("FSQL_REASONING_HTTP_SYSTEM_TAG");
}

/* ------------------------------------------------------------------- */
/* Publish the bridge environment, and reload the tier's instance when */
/* the published configuration is not the one the instance was loaded  */
/* with.                                                             */
/* ------------------------------------------------------------------- */

/* Publishes the text-to-SQL tier's settings plus this session's own
 * overrides, and (re)loads the tier's plugin instance when the
 * effective configuration no longer matches the loaded one.
 *
 * WHY THE RELOAD: the reasoning plugin reads its configuration ONCE,
 * when it is loaded, and bakes it into the loaded instance -- the
 * plugin's ABI has no per-dispatch configuration read, and the
 * vendored core never reads the environment at all. A session's
 * model/THINK override is published into the environment, so it only
 * reaches the plugin if the instance is loaded again with that
 * environment in place. That is what the fingerprint decides.
 *
 * THE COST: the tier holds ONE instance, shared by every session, so
 * two sessions asking for different models make the tier reload
 * between their calls. A session that overrides nothing never
 * triggers a reload.
 *
 * Caller MUST hold the tier's dispatch lock (g_load_lock): the ctx is
 * single-thread affine, and the load replaces the plugin attached to
 * it. Returns false with a one-line reason on a load failure. */
static bool
generate_env_and_reload(fsql_ctx *ctx, unsigned long long session_id,
                         const char *system_tag, char *errbuf)
{
    uint64_t fp;
    int rc;

    /* The environment lock is taken around the publish+load window and
     * released again before the dispatch: the plugin does not read the
     * environment during a dispatch, so holding it across the network
     * round trip would only serialise the tiers against each other. */
    fractal_config_env_lock();
    apply_generate_env_locked(system_tag);
    fractal_config_apply_env_overrides(session_id, FSQL_CFG_TIER_T2S);
    fp = fractal_config_env_fingerprint();
    if (!g_t2s_fp_valid || fp != g_t2s_fp) {
        rc = checked_load_reasoning(ctx);
        if (rc != FSQL_OK) {
            fractal_config_env_unlock();
            {
                const char *err = g_plugin_verr[0] ? g_plugin_verr : fsql_last_error(ctx);
                char detail[T2S_DETAIL_MAX + sizeof T2S_DETAIL_MARK];
                t2s_detail_bounded(err && *err ? err : "(no detail)",
                                   detail, sizeof detail);
                SFS_INIT_ERROR(errbuf,
                    "fractal_t2s_generate: failed to load reasoning plugin (rc=%d): %s",
                    rc, detail);
            }
            return false;
        }
        /* Fingerprinted AFTER the load, so it describes the
         * environment the loaded instance actually saw. */
        g_t2s_fp = fractal_config_env_fingerprint();
        g_t2s_fp_valid = true;
    }
    fractal_config_env_unlock();
    return true;
}

/* The review tier's twin of generate_env_and_reload. The review tier
 * unsets the response mode and the system tag, so its environment
 * differs from the generate tier's -- but both publish on the same
 * variables, which is why the environment lock is shared. */
static bool
review_env_and_reload(fsql_ctx *ctx, unsigned long long session_id,
                       char *errbuf)
{
    uint64_t fp;
    int rc;

    fractal_config_env_lock();
    apply_review_env_locked();
    fractal_config_apply_env_overrides(session_id, FSQL_CFG_TIER_T2S);
    fp = fractal_config_env_fingerprint();
    if (!g_review_fp_valid || fp != g_review_fp) {
        rc = checked_load_reasoning(ctx);
        if (rc != FSQL_OK) {
            fractal_config_env_unlock();
            {
                const char *err = g_plugin_verr[0] ? g_plugin_verr : fsql_last_error(ctx);
                char detail[T2S_DETAIL_MAX + sizeof T2S_DETAIL_MARK];
                t2s_detail_bounded(err && *err ? err : "(no detail)",
                                   detail, sizeof detail);
                SFS_INIT_ERROR(errbuf,
                    "fractal_t2s_review: failed to load reasoning plugin (rc=%d): %s",
                    rc, detail);
            }
            return false;
        }
        g_review_fp = fractal_config_env_fingerprint();
        g_review_fp_valid = true;
    }
    fractal_config_env_unlock();
    return true;
}

static bool
ensure_generate_loaded(unsigned long long session_id, fsql_ctx *ctx,
                       bool already_loaded, const char *system_tag, char *errbuf)
{
    if (already_loaded) return true;
    if (!ensure_env_config(errbuf)) return false;
    /* The plugin path is read UNDER the load lock: apply_provider frees
     * the old copy before installing the new one, so an unlocked read of
     * the pointer races that free (a stale non-NULL value would send the
     * dispatch down the "plugin configured" path when the config says
     * otherwise). The value is only tested here -- the dispatch that
     * actually uses it re-reads the config under the lock. */
    {
        bool no_plugin;
        load_lock();
        no_plugin = (g_cfg.reasoning_plugin == NULL);
        load_unlock();
        if (no_plugin) {
            SFS_INIT_ERROR(errbuf,
                "fractal_t2s_generate: no reasoning plugin configured. Set reasoning_plugin "
                "in fractalsqld.conf and run `fsqlctl reload`, or set "
                "FRACTALSQL_REASONING_PLUGIN in fractalsqld's environment at startup");
            return false;
        }
    }
    load_lock();
    if (!generate_env_and_reload(ctx, session_id, system_tag, errbuf)) {
        load_unlock();
        return false;
    }
    load_unlock();
    fractal_session_mark_t2s_loaded(session_id);
    return true;
}

static bool
ensure_review_loaded(unsigned long long session_id, fsql_ctx *ctx,
                     bool already_loaded, char *errbuf)
{
    if (already_loaded) return true;
    if (!ensure_env_config(errbuf)) return false;
    /* Under the load lock -- see ensure_generate_loaded's note. */
    {
        bool no_plugin;
        load_lock();
        no_plugin = (g_cfg.reasoning_plugin == NULL);
        load_unlock();
        if (no_plugin) {
            SFS_INIT_ERROR(errbuf,
                "fractal_t2s_review: no reasoning plugin configured. Set reasoning_plugin "
                "in fractalsqld.conf and run `fsqlctl reload`, or set "
                "FRACTALSQL_REASONING_PLUGIN in fractalsqld's environment at startup");
            return false;
        }
    }
    load_lock();
    if (!review_env_and_reload(ctx, session_id, errbuf)) {
        load_unlock();
        return false;
    }
    load_unlock();
    fractal_session_mark_review_loaded(session_id);
    return true;
}

/* ==================================================================== */
/* fractal_t2s_generate(session_id, prompt, context_text, system_tag)   */
/*   -> TEXT (candidate SQL, code-mode-extracted)                       */
/* ==================================================================== */

FRACTAL_EXPORT bool
fractal_t2s_generate_init(UDF_INIT *initid, UDF_ARGS *args, char *message)
{
    if (args->arg_count != 4) {
        SFS_INIT_ERROR(message,
            "fractal_t2s_generate(session_id, prompt, context_text, system_tag): "
            "expected 4 arguments, got %u", args->arg_count);
        return true;
    }
    args->arg_type[0] = INT_RESULT;
    args->arg_type[1] = STRING_RESULT;
    args->arg_type[2] = STRING_RESULT;
    args->arg_type[3] = STRING_RESULT;
    return str_out_generic_init(initid, message, FRACTAL_MAX_AI_RESPONSE_BYTES);
}

FRACTAL_EXPORT void
fractal_t2s_generate_deinit(UDF_INIT *initid) { str_out_generic_deinit(initid); }

FRACTAL_EXPORT char *
fractal_t2s_generate(UDF_INIT *initid, UDF_ARGS *args, char *result,
                     unsigned long *length, char *is_null, char *error)
{
    str_out_ctx *so = (str_out_ctx *) initid->ptr;
    char    errbuf[MYSQL_ERRMSG_SIZE];
    unsigned long long sid;
    const char *context_json; unsigned long context_len;
    const char *system_tag;
    bool    loaded = false;
    fsql_ctx *ctx;
    fsql_ai_response_t resp;
    char err_copy[T2S_DETAIL_MAX + 1];
    int     rc;
    char   *s;
    (void) result;

    if (args->args[0] == NULL || args->args[1] == NULL) { *is_null = 1; return NULL; }
    if (args->lengths[1] > FRACTAL_T2S_MAX_INPUT_BYTES) { *error = 1; return NULL; }

    if (args->args[2] != NULL) {
        if (args->lengths[2] > FRACTAL_T2S_MAX_INPUT_BYTES) { *error = 1; return NULL; }
        context_json = args->args[2];
        context_len  = args->lengths[2];
    } else {
        context_json = "{}";
        context_len  = 2;
    }
    /* Copy with the ABI-given length and NUL-terminate: the UDF ABI does
     * not terminate string arguments (the same fact the session/ctx
     * comment below concedes for args[1]/[2]), and a raw pointer here
     * would let setenv()'s strlen run off the end of the record buffer. */
    char system_tag_buf[64];
    if (args->args[3] != NULL && args->lengths[3] > 0) {
        if (args->lengths[3] >= sizeof system_tag_buf) {
            *error = 1; return NULL;
        }
        memcpy(system_tag_buf, args->args[3], args->lengths[3]);
        system_tag_buf[args->lengths[3]] = '\0';
        system_tag = system_tag_buf;
    } else {
        system_tag = NULL;   /* ensure_generate_loaded tolerates it */
    }

    sid = (unsigned long long) *(long long *) args->args[0];

    ctx = fractal_session_acquire_t2s(sid, &loaded);
    if (ctx == NULL) {
        SFS_INIT_ERROR(errbuf,
            "fractal_t2s_generate: session acquire failed for id %llu", sid);
        *error = 1; return NULL;
    }

    if (!ensure_generate_loaded(sid, ctx, loaded, system_tag, errbuf)) {
        fractal_session_release_tier();
        *error = 1; return NULL;
    }

    memset(&resp, 0, sizeof(resp));
    /* The plugin's configuration is baked in when the instance is
     * loaded, so every dispatch republishes the tier's settings (plus
     * this session's own overrides) and reloads the instance if that
     * configuration is not the one the instance was loaded with. */
    load_lock();
    if (!generate_env_and_reload(ctx, sid, system_tag, errbuf)) {
        load_unlock();
        fractal_session_release_tier();
        *error = 1; return NULL;
    }
    rc = fsql_dispatch_ai(ctx, args->args[1], args->lengths[1],
                          context_json, context_len, &resp);
    /* The core writes its error message into the context, and the tier's
     * context is shared by every connection that uses the tier: read the
     * message while the tier's lock is still held, or the read races
     * another thread's dispatch (ThreadSanitizer sees exactly that). */
    err_copy[0] = '\0';
    if (rc != FSQL_OK || resp.rc != 0) {
        const char *e = fsql_last_error(ctx);
        if (e) snprintf(err_copy, sizeof err_copy, "%s", e);
    }
    load_unlock();
    if (rc != FSQL_OK || resp.rc != 0) {
        const char *err = err_copy;
        char detail[T2S_DETAIL_MAX + sizeof T2S_DETAIL_MARK];
        t2s_detail_bounded(err && *err ? err : "(no detail)",
                           detail, sizeof detail);
        /* Mirrored to stderr via SFS_INIT_ERROR: a plain *error=1 here
         * surfaces only as the orchestrating procedure's generic
         * "generate dispatch failed" NULL, hiding the plugin's actual
         * reason (e.g. code-mode fence extraction failure). */
        SFS_INIT_ERROR(errbuf,
            "fractal_t2s_generate: dispatch failed (rc=%d, resp.rc=%d): %s",
            rc, resp.rc, detail);
        fsql_ai_response_free(&resp);
        fractal_session_release_tier();
        *error = 1; return NULL;
    }
    if (resp.summary_len > FRACTAL_MAX_AI_RESPONSE_BYTES) {
        SFS_INIT_ERROR(errbuf,
            "fractal_t2s_generate: response %zu bytes exceeds "
            "FRACTAL_MAX_AI_RESPONSE_BYTES", resp.summary_len);
        fsql_ai_response_free(&resp);
        fractal_session_release_tier();
        *error = 1; return NULL;
    }
    /* The rc==0 dispatch contract says summary is non-NULL, but the
     * copy below would crash on a contract-violating plugin -- a
     * plugin bug gets a clean error, not a segfault. */
    if (resp.summary == NULL) {
        SFS_INIT_ERROR(errbuf,
            "fractal_t2s_generate: reasoning plugin returned a NULL summary "
            "on a success status -- likely a plugin bug");
        fsql_ai_response_free(&resp);
        fractal_session_release_tier();
        *error = 1; return NULL;
    }

    if (resp.summary_len > 0 && memchr(resp.summary, '\0', resp.summary_len) != NULL) {
        SFS_INIT_ERROR(errbuf,
            "fractal_t2s_generate: reasoning plugin returned a response with an embedded NUL "
            "-- likely a plugin bug");
        fsql_ai_response_free(&resp);
        fractal_session_release_tier();
        *error = 1; return NULL;
    }

    s = str_out_set(so, resp.summary, resp.summary_len, length);
    fsql_ai_response_free(&resp);
    fractal_session_release_tier();
    if (s == NULL) { *error = 1; return NULL; }
    *is_null = 0;
    return s;
}

/* ==================================================================== */
/* fractal_t2s_review(session_id, question, candidate_sql)              */
/*   -> TEXT (NULL = PASS, else the model's critique, which feeds       */
/*      straight back into the next GENERATE attempt as retry feedback, */
/*      the same NULL-means-pass convention as                         */
/*      fractal_t2s_check_allowlist)                                    */
/* ==================================================================== */

FRACTAL_EXPORT bool
fractal_t2s_review_init(UDF_INIT *initid, UDF_ARGS *args, char *message)
{
    if (args->arg_count != 3) {
        SFS_INIT_ERROR(message,
            "fractal_t2s_review(session_id, question, candidate_sql): "
            "expected 3 arguments, got %u", args->arg_count);
        return true;
    }
    args->arg_type[0] = INT_RESULT;
    args->arg_type[1] = STRING_RESULT;
    args->arg_type[2] = STRING_RESULT;
    return str_out_generic_init(initid, message, FRACTAL_MAX_AI_RESPONSE_BYTES);
}

/* Builds the review prompt into a heap buffer sized to fit the question
 * and the candidate SQL EXACTLY.
 *
 * The prompt is sized from its inputs, so it is never truncated. That
 * matters here: this function's PASS/FAIL verdict is its return value
 * and feeds straight back into the next GENERATE attempt as retry
 * feedback, so the model must grade exactly the request the caller sent.
 *
 * The inputs are copied by length rather than by %.*s, so a NUL inside
 * the question is carried through instead of silently ending the copy
 * early (the UDF ABI does not NUL-terminate string arguments). */
static char *
t2s_review_build_prompt(const char *question, size_t qlen,
                         const char *sql, size_t slen,
                         size_t *out_len)
{
    static const char lead[] = "Original request: ";
    static const char mid[]  = "\n\nCandidate SQL:\n";
    static const char tail[] =
        "\n\nDoes this candidate correctly and completely answer the request? "
        "Answer PASS or FAIL on the first line, then explain briefly.";

    size_t lead_len = sizeof lead - 1;
    size_t mid_len  = sizeof mid - 1;
    size_t tail_len = sizeof tail - 1;
    size_t total    = lead_len + qlen + mid_len + slen + tail_len + 1;
    char  *buf      = (char *) malloc(total);
    if (buf == NULL) return NULL;

    memcpy(buf, lead, lead_len);
    memcpy(buf + lead_len, question, qlen);
    memcpy(buf + lead_len + qlen, mid, mid_len);
    memcpy(buf + lead_len + qlen + mid_len, sql, slen);
    memcpy(buf + lead_len + qlen + mid_len + slen, tail, tail_len);
    buf[total - 1] = '\0';
    *out_len = total - 1;
    return buf;
}

FRACTAL_EXPORT void
fractal_t2s_review_deinit(UDF_INIT *initid) { str_out_generic_deinit(initid); }

FRACTAL_EXPORT char *
fractal_t2s_review(UDF_INIT *initid, UDF_ARGS *args, char *result,
                   unsigned long *length, char *is_null, char *error)
{
    str_out_ctx *so = (str_out_ctx *) initid->ptr;
    char    errbuf[MYSQL_ERRMSG_SIZE];
    unsigned long long sid;
    bool    loaded = false;
    fsql_ctx *ctx;
    fsql_ai_response_t resp;
    char err_copy[T2S_DETAIL_MAX + 1];
    int     rc;
    char   *prompt;
    const char *p;
    size_t  plen;
    bool    passed;
    char   *s;
    (void) result;

    if (args->args[0] == NULL || args->args[1] == NULL || args->args[2] == NULL) { *is_null = 1; return NULL; }
    if (args->lengths[1] > FRACTAL_T2S_MAX_INPUT_BYTES ||
        args->lengths[2] > FRACTAL_T2S_MAX_SQL_BYTES) { *error = 1; return NULL; }

    sid = (unsigned long long) *(long long *) args->args[0];

    ctx = fractal_session_acquire_review(sid, &loaded);
    if (ctx == NULL) {
        SFS_INIT_ERROR(errbuf,
            "fractal_t2s_review: session acquire failed for id %llu", sid);
        *error = 1; return NULL;
    }

    if (!ensure_review_loaded(sid, ctx, loaded, errbuf)) {
        fractal_session_release_tier();
        *error = 1; return NULL;
    }

    /* The prompt is sized from its inputs, so it is never truncated:
     * see t2s_review_build_prompt for why a cut-off question is not
     * an acceptable outcome here. */
    prompt = t2s_review_build_prompt(args->args[1], args->lengths[1],
                                     args->args[2], args->lengths[2], &plen);
    if (prompt == NULL)
    {
        SFS_INIT_ERROR(errbuf,
            "fractal_t2s_review: out of memory building the review prompt");
        fractal_session_release_tier();
        *error = 1; return NULL;
    }

    memset(&resp, 0, sizeof(resp));
    load_lock();
    if (!review_env_and_reload(ctx, sid, errbuf)) {
        load_unlock();
        fractal_session_release_tier();
        free(prompt);
        *error = 1; return NULL;
    }
    rc = fsql_dispatch_ai(ctx, prompt, plen, "{}", 2, &resp);
    /* The core writes its error message into the context, and the tier's
     * context is shared by every connection that uses the tier: read the
     * message while the tier's lock is still held, or the read races
     * another thread's dispatch (ThreadSanitizer sees exactly that). */
    err_copy[0] = '\0';
    if (rc != FSQL_OK || resp.rc != 0) {
        const char *e = fsql_last_error(ctx);
        if (e) snprintf(err_copy, sizeof err_copy, "%s", e);
    }
    load_unlock();
    if (rc != FSQL_OK || resp.rc != 0) {
        const char *err = err_copy;
        char detail[T2S_DETAIL_MAX + sizeof T2S_DETAIL_MARK];
        t2s_detail_bounded(err && *err ? err : "(no detail)",
                           detail, sizeof detail);
        /* Same stderr mirror as fractal_t2s_generate's dispatch branch:
         * a bare *error=1 would only ever show as a NULL review verdict. */
        SFS_INIT_ERROR(errbuf,
            "fractal_t2s_review: dispatch failed (rc=%d, resp.rc=%d): %s",
            rc, resp.rc, detail);
        fsql_ai_response_free(&resp);
        fractal_session_release_tier();
        free(prompt);
        *error = 1; return NULL;
    }
    if (resp.summary_len > FRACTAL_MAX_AI_RESPONSE_BYTES) {
        SFS_INIT_ERROR(errbuf,
            "fractal_t2s_review: response %zu bytes exceeds "
            "FRACTAL_MAX_AI_RESPONSE_BYTES", resp.summary_len);
        fsql_ai_response_free(&resp);
        fractal_session_release_tier();
        free(prompt);
        *error = 1; return NULL;
    }
    /* The rc==0 dispatch contract says summary is non-NULL, but the
     * scan/copy below would deref NULL on a contract-violating plugin
     * -- a plugin bug gets a clean error, not a segfault. */
    if (resp.summary == NULL) {
        SFS_INIT_ERROR(errbuf,
            "fractal_t2s_review: reasoning plugin returned a NULL summary "
            "on a success status -- likely a plugin bug");
        fsql_ai_response_free(&resp);
        fractal_session_release_tier();
        free(prompt);
        *error = 1; return NULL;
    }

    p = resp.summary;
    size_t rem = resp.summary_len;
    while (rem > 0 && isspace((unsigned char) *p)) { p++; rem--; }
    /* The verdict is the WORD pass at the front of the answer, in any case: "Password column is missing" and
     * "Passage of time ..." begin with the same four letters and are critiques, not a pass. A pass that is
     * wrongly read as a critique costs a retry; a critique wrongly read as a pass lets a bad candidate through. */
    passed = (rem >= 4 &&
              tolower((unsigned char) p[0]) == 'p' && tolower((unsigned char) p[1]) == 'a' &&
              tolower((unsigned char) p[2]) == 's' && tolower((unsigned char) p[3]) == 's' &&
              (rem == 4 || !(isalnum((unsigned char) p[4]) || p[4] == '_')));

    if (passed) {
        fsql_ai_response_free(&resp);
        fractal_session_release_tier();
        free(prompt);
        *is_null = 1;
        return NULL;
    }

    if (resp.summary_len > 0 && memchr(resp.summary, '\0', resp.summary_len) != NULL) {
        SFS_INIT_ERROR(errbuf,
            "fractal_t2s_review: reasoning plugin returned a response with an embedded NUL "
            "-- likely a plugin bug");
        fsql_ai_response_free(&resp);
        fractal_session_release_tier();
        *error = 1; return NULL;
    }

    s = str_out_set(so, resp.summary, resp.summary_len, length);
    fsql_ai_response_free(&resp);
    fractal_session_release_tier();
    free(prompt);
    if (s == NULL) { *error = 1; return NULL; }
    *is_null = 0;
    return s;
}

/* ==================================================================== */
/* fractal_t2s_check_allowlist(sql) -> TEXT                             */
/*   NULL = passes; else a human-readable rejection reason, suitable    */
/*   to feed straight back into the next GENERATE attempt as feedback.  */
/*   Pure text/lexical validation: no database access, no LLM call.     */
/*   See this file's own header comment for the full MariaDB-dialect    */
/*   design rationale (WITH-clause skip, INTO OUTFILE/DUMPFILE gate).   */
/* ==================================================================== */

typedef struct { const char *s; size_t len; size_t pos; } t2s_scan;

static bool
t2s_is_ident_char(unsigned char c) { return isalnum(c) || c == '_' || c == '$'; }

/* Skips whitespace and every MariaDB comment form (--<ws>, #, block
 * comments) at the current position, repeatedly, until none remain. */
static void
t2s_skip_ws_comments(t2s_scan *sc)
{
    bool moved = true;
    while (moved && sc->pos < sc->len) {
        moved = false;
        while (sc->pos < sc->len && isspace((unsigned char) sc->s[sc->pos])) { sc->pos++; moved = true; }
        /* `--<ws>` and `#` line comments both run to end-of-line. */
        if ((sc->pos + 1 < sc->len && sc->s[sc->pos] == '-' && sc->s[sc->pos + 1] == '-' &&
             (sc->pos + 2 >= sc->len || isspace((unsigned char) sc->s[sc->pos + 2]))) ||
            (sc->pos < sc->len && sc->s[sc->pos] == '#')) {
            while (sc->pos < sc->len && sc->s[sc->pos] != '\n') sc->pos++;
            moved = true;
        } else if (sc->pos + 1 < sc->len && sc->s[sc->pos] == '/' && sc->s[sc->pos + 1] == '*') {
            sc->pos += 2;
            while (sc->pos + 1 < sc->len && !(sc->s[sc->pos] == '*' && sc->s[sc->pos + 1] == '/'))
                sc->pos++;
            sc->pos = (sc->pos + 1 < sc->len) ? sc->pos + 2 : sc->len;
            moved = true;
        }
    }
}

/* sc->s[sc->pos] must be a quote char ('\'', '"', or '`') on entry.
 * Advances past the matching close, handling backslash-escapes
 * (single/double-quoted only, see this file's NO_BACKSLASH_ESCAPES
 * limitation note) and doubled-quote escapes (all three quote kinds). */
static void
t2s_skip_quoted(t2s_scan *sc)
{
    char q = sc->s[sc->pos];
    sc->pos++;
    while (sc->pos < sc->len) {
        char c = sc->s[sc->pos];
        if (c == '\\' && q != '`' && sc->pos + 1 < sc->len) { sc->pos += 2; continue; }
        if (c == q) {
            if (sc->pos + 1 < sc->len && sc->s[sc->pos + 1] == q) { sc->pos += 2; continue; }
            sc->pos++;
            return;
        }
        sc->pos++;
    }
}

/* Case-insensitive keyword match at the current position, requiring a
 * non-identifier char (or end of input) immediately after: a real
 * word-boundary match, not a prefix match ("SELECTOR" must not match
 * "SELECT"). Advances past the keyword on success; does not skip
 * trailing whitespace (caller's job). */
static bool
t2s_match_kw(t2s_scan *sc, const char *kw)
{
    size_t klen = strlen(kw);
    if (sc->pos + klen > sc->len) return false;
    for (size_t i = 0; i < klen; i++)
        if (tolower((unsigned char) sc->s[sc->pos + i]) != tolower((unsigned char) kw[i]))
            return false;
    if (sc->pos + klen < sc->len && t2s_is_ident_char((unsigned char) sc->s[sc->pos + klen]))
        return false;
    sc->pos += klen;
    return true;
}

/* sc->s[sc->pos] must be '(' on entry. Advances past the matching
 * close paren (quote-aware, so a ')' inside a string literal doesn't
 * miscount). Returns false if the parens never balance before EOF. */
static bool
t2s_skip_paren_balanced(t2s_scan *sc)
{
    int depth = 0;
    while (sc->pos < sc->len) {
        char c = sc->s[sc->pos];
        if (c == '\'' || c == '"' || c == '`') { t2s_skip_quoted(sc); continue; }
        if (c == '(') { depth++; sc->pos++; continue; }
        if (c == ')') {
            depth--;
            sc->pos++;
            if (depth == 0) return true;
            continue;
        }
        sc->pos++;
    }
    return false;
}

/* Counts top-level (paren-depth-0, outside quotes/comments) SQL
 * statements in `sql`, i.e. semicolon-separated chunks that contain
 * at least one non-whitespace, non-comment token. A single statement
 * with a harmless trailing semicolon (and/or trailing whitespace/
 * comments) still counts as 1, matching how a normal SQL client would
 * treat it. This must NOT reject the common case of a generated
 * statement ending in ";". */
static int
t2s_count_statements(const char *sql, size_t len)
{
    t2s_scan sc = { sql, len, 0 };
    int  n_stmts = 0;
    bool any_content = false;

    while (sc.pos < sc.len) {
        char c = sc.s[sc.pos];
        if (c == '\'' || c == '"' || c == '`') { t2s_skip_quoted(&sc); any_content = true; continue; }
        if (c == '(' || c == ')') { sc.pos++; any_content = true; continue; }
        if (c == ';') {
            sc.pos++;
            if (any_content) n_stmts++;
            any_content = false;
            continue;
        }
        if (isspace((unsigned char) c)) { sc.pos++; continue; }
        if ((c == '-' && sc.pos + 1 < sc.len && sc.s[sc.pos + 1] == '-') ||
            c == '#' ||
            (c == '/' && sc.pos + 1 < sc.len && sc.s[sc.pos + 1] == '*')) {
            size_t before = sc.pos;
            t2s_skip_ws_comments(&sc);
            if (sc.pos == before) sc.pos++;   /* defensive: never spin */
            continue;
        }
        any_content = true;
        sc.pos++;
    }
    if (any_content) n_stmts++;
    return n_stmts;
}

/* Classifies the TOP-LEVEL statement keyword, skipping past a leading
 * WITH clause's CTE definitions first (see this file's header comment
 * on why this matters for MariaDB specifically: a CTE can feed a
 * top-level DML statement even though the CTE bodies themselves can
 * only be SELECTs). Returns one of "SELECT"/"INSERT"/"UPDATE"/
 * "DELETE"/"REPLACE"/"OTHER", or NULL if the WITH clause itself is
 * malformed (unbalanced parens / missing AS); treated as a parse
 * failure by the caller. */
#define T2S_MAX_PAREN_DEPTH 32

static const char *
t2s_classify_leading_stmt_d(const char *sql, size_t len, int depth)
{
    t2s_scan sc = { sql, len, 0 };
    t2s_skip_ws_comments(&sc);
    if (sc.pos >= sc.len) return "OTHER";   /* empty; caller's statement-count check already rejects this */

    if (t2s_match_kw(&sc, "WITH")) {
        t2s_skip_ws_comments(&sc);
        t2s_match_kw(&sc, "RECURSIVE");   /* optional, don't care either way */
        t2s_skip_ws_comments(&sc);
        for (;;) {
            if (sc.pos < sc.len && sc.s[sc.pos] == '`') t2s_skip_quoted(&sc);
            else { while (sc.pos < sc.len && t2s_is_ident_char((unsigned char) sc.s[sc.pos])) sc.pos++; }
            t2s_skip_ws_comments(&sc);
            if (sc.pos < sc.len && sc.s[sc.pos] == '(') {
                /* optional column-name list before AS */
                if (!t2s_skip_paren_balanced(&sc)) return NULL;
                t2s_skip_ws_comments(&sc);
            }
            if (!t2s_match_kw(&sc, "AS")) return NULL;
            t2s_skip_ws_comments(&sc);
            if (sc.pos >= sc.len || sc.s[sc.pos] != '(') return NULL;
            if (!t2s_skip_paren_balanced(&sc)) return NULL;
            t2s_skip_ws_comments(&sc);
            if (sc.pos < sc.len && sc.s[sc.pos] == ',') { sc.pos++; t2s_skip_ws_comments(&sc); continue; }
            break;
        }
    }

    /* A leading '(' at the top level (after any WITH-clause) is only
     * valid MariaDB grammar for a parenthesized SELECT/set-operation.
     * DML statements cannot be parenthesized at statement level -- so the
     * statement INSIDE the parentheses decides, not the parenthesis: a
     * parenthesized DML is not a SELECT, and must not be allowed
     * through as one. Nesting is bounded: a statement nested deeper than
     * T2S_MAX_PAREN_DEPTH is refused rather than recursed into. */
    if (sc.pos < sc.len && sc.s[sc.pos] == '(') {
        size_t inner_start = sc.pos + 1;
        if (depth >= T2S_MAX_PAREN_DEPTH) return NULL;
        if (!t2s_skip_paren_balanced(&sc)) return NULL;
        /* sc.pos is one past the matching ')'. */
        if (sc.pos < 1) return NULL;
        {
            size_t inner_len = sc.pos - 1 - inner_start;
            const char *inner = t2s_classify_leading_stmt_d(sql + inner_start, inner_len, depth + 1);
            if (inner == NULL) return NULL;
            if (strcmp(inner, "SELECT") != 0) return "OTHER";
            return "SELECT";
        }
    }

    if (t2s_match_kw(&sc, "SELECT"))  return "SELECT";
    if (t2s_match_kw(&sc, "INSERT"))  return "INSERT";
    if (t2s_match_kw(&sc, "UPDATE"))  return "UPDATE";
    if (t2s_match_kw(&sc, "DELETE"))  return "DELETE";
    if (t2s_match_kw(&sc, "REPLACE")) return "REPLACE";
    return "OTHER";
}

static const char *
t2s_classify_leading_stmt(const char *sql, size_t len)
{
    return t2s_classify_leading_stmt_d(sql, len, 0);
}

/* Whole-statement (all depths) scan for INTO OUTFILE / INTO DUMPFILE,
 * outside quotes/comments. See this file's header comment: rejected
 * unconditionally regardless of allowed_statements mode. */
static bool
t2s_has_into_outfile(const char *sql, size_t len)
{
    t2s_scan sc = { sql, len, 0 };
    while (sc.pos < sc.len) {
        char c = sc.s[sc.pos];
        if (c == '\'' || c == '"' || c == '`') { t2s_skip_quoted(&sc); continue; }
        if ((c == '-' && sc.pos + 1 < sc.len && sc.s[sc.pos + 1] == '-') ||
            c == '#' ||
            (c == '/' && sc.pos + 1 < sc.len && sc.s[sc.pos + 1] == '*')) {
            size_t before = sc.pos;
            t2s_skip_ws_comments(&sc);
            if (sc.pos == before) sc.pos++;
            continue;
        }
        if (t2s_match_kw(&sc, "INTO")) {
            t2s_scan save = sc;
            t2s_skip_ws_comments(&sc);
            if (t2s_match_kw(&sc, "OUTFILE") || t2s_match_kw(&sc, "DUMPFILE"))
                return true;
            sc = save;
            continue;
        }
        sc.pos++;
    }
    return false;
}

/* MariaDB executes the contents of a versioned comment (slash-star-
 * bang-star), MariaDB's own executable comment (slash-star-M-bang) and an optimizer-hint comment (slash-star-plus) as
 * statement text, so neither is inert here the way a plain block
 * comment is. Any such comment in candidate SQL is rejected outright
 * (over-rejection is this gate's stated failure direction): splicing
 * tokens into one would otherwise defeat both the statement counter
 * and the INTO OUTFILE scan -- e.g.
 *   SELECT 1 INTO <slash-star-bang> OUTFILE star-slash '/tmp/x'
 * passes both scanners as written while the server executes the
 * outfile write. The scan is quote- and plain-comment-aware, so a
 * literal inside a string value does not false-positive. */
static bool
t2s_has_exec_comment(const char *sql, size_t len)
{
    t2s_scan sc = { sql, len, 0 };
    while (sc.pos < sc.len) {
        char c = sc.s[sc.pos];
        if (c == '\'' || c == '"' || c == '`') { t2s_skip_quoted(&sc); continue; }
        if (c == '/' && sc.pos + 1 < sc.len && sc.s[sc.pos + 1] == '*') {
            /* MySQL's executable comment (!), an optimizer hint (+) and MariaDB's own
             * executable comment (M!, upper or lower case) all run their contents as SQL. */
            if (sc.pos + 2 < sc.len &&
                (sc.s[sc.pos + 2] == '!' || sc.s[sc.pos + 2] == '+'))
                return true;
            if (sc.pos + 3 < sc.len &&
                (sc.s[sc.pos + 2] == 'M' || sc.s[sc.pos + 2] == 'm') && sc.s[sc.pos + 3] == '!')
                return true;
            /* plain comment: skip to its close, same loop shape as
             * t2s_skip_ws_comments */
            sc.pos += 2;
            while (sc.pos + 1 < sc.len && !(sc.s[sc.pos] == '*' && sc.s[sc.pos + 1] == '/'))
                sc.pos++;
            sc.pos = (sc.pos + 1 < sc.len) ? sc.pos + 2 : sc.len;
            continue;
        }
        sc.pos++;
    }
    return false;
}

/* ==================================================================== */
/* fractal_t2s_references(sql) -> JSON STRING                           */
/*   Every name in the statement that could be a function call or a     */
/*   view, as [[called, backticked, part1 [, part2 [, part3]]], ...].   */
/*   `called` is 1 when "(" follows the name. Lexical only: the caller  */
/*   (fractal_t2s_check_routines) asks the catalog what each name is.   */
/*   NULL when the names cannot be listed completely.                   */
/* ==================================================================== */

#define T2S_REF_PARTS     3
#define T2S_REF_PART_MAX  256
#define T2S_REF_OUT_MAX   (256u * 1024u)

typedef struct { char *s; size_t len, cap; unsigned count; bool bad; } t2s_refs;

static bool
t2s_name_char(unsigned char c) { return isalnum(c) || c == '_' || c == '$' || c >= 0x80; }

static void
t2s_refs_put(t2s_refs *r, const char *p, size_t n)
{
    if (r->bad) return;
    if (r->len + n + 1 > r->cap) {
        size_t cap = r->cap ? r->cap : 512;
        while (cap < r->len + n + 1) cap *= 2;
        char *ns = cap <= 2 * T2S_REF_OUT_MAX ? realloc(r->s, cap) : NULL;
        if (ns == NULL) { r->bad = true; return; }
        r->s = ns; r->cap = cap;
    }
    memcpy(r->s + r->len, p, n);
    r->len += n;
    r->s[r->len] = '\0';
}

static void
t2s_refs_add(t2s_refs *r, bool called, bool backticked, char part[][T2S_REF_PART_MAX], int nparts)
{
    char entry[16 + T2S_REF_PARTS * (2 * T2S_REF_PART_MAX + 4)];
    size_t n = (size_t) snprintf(entry, sizeof entry, "[%d,%d", called ? 1 : 0, backticked ? 1 : 0);
    for (int i = 0; i < nparts; i++) {
        entry[n++] = ','; entry[n++] = '"';
        for (const char *q = part[i]; *q; q++) {
            unsigned char c = (unsigned char) *q;
            if (c < 0x20) { r->bad = true; return; }      /* no real name holds a control byte */
            if (c == '"' || c == '\\') entry[n++] = '\\';
            entry[n++] = (char) c;
        }
        entry[n++] = '"';
    }
    entry[n++] = ']';
    entry[n] = '\0';
    if (r->s != NULL && strstr(r->s, entry) != NULL) return;       /* listed already */
    if (r->len + n > T2S_REF_OUT_MAX || r->count >= 1000) { r->bad = true; return; }
    if (r->count++) t2s_refs_put(r, ",", 1);
    t2s_refs_put(r, entry, n);
}

/* Whitespace and comments. A "--" is a comment only before whitespace, a control byte or the end. */
static size_t
t2s_ref_gap(const char *s, size_t len, size_t i)
{
    for (;;) {
        if (i < len && (isspace((unsigned char) s[i]))) { i++; continue; }
        if (i < len && (s[i] == '#' ||
            (s[i] == '-' && i + 1 < len && s[i + 1] == '-' &&
             (i + 2 >= len || (unsigned char) s[i + 2] <= ' ' || s[i + 2] == 0x7f)))) {
            while (i < len && s[i] != '\n') i++;
            continue;
        }
        if (i + 1 < len && s[i] == '/' && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i = i + 1 < len ? i + 2 : len;
            continue;
        }
        return i;
    }
}

/* One name part at i: bare, `quoted` or "quoted" (an identifier under ANSI_QUOTES). Returns the position
 * after it, or i when there is none. A bare run of digits is a number, not a name. */
static size_t
t2s_ref_part(const char *s, size_t len, size_t i, bool escapes, char *out, bool *backticked, bool *overlong)
{
    size_t n = 0, j = i;
    *backticked = false;
    if (j < len && (s[j] == '`' || s[j] == '"')) {
        char q = s[j++];
        while (j < len) {
            if (escapes && q == '"' && s[j] == '\\' && j + 1 < len) j++;
            else if (s[j] == q) {
                if (j + 1 < len && s[j + 1] == q) j++;
                else break;
            }
            if (n + 1 < T2S_REF_PART_MAX) out[n++] = s[j]; else if (q == '`') *overlong = true;
            j++;
        }
        out[n] = '\0';
        *backticked = (q == '`');
        return j < len ? j + 1 : len;
    }
    bool digits_only = true;
    while (j < len && t2s_name_char((unsigned char) s[j])) {
        if (!isdigit((unsigned char) s[j])) digits_only = false;
        if (n + 1 < T2S_REF_PART_MAX) out[n++] = s[j]; else *overlong = true;
        j++;
    }
    out[n] = '\0';
    return (j == i || digits_only) ? i : j;
}

static void
t2s_list_references(const char *s, size_t len, bool escapes, t2s_refs *r)
{
    char part[T2S_REF_PARTS][T2S_REF_PART_MAX];
    size_t i = t2s_ref_gap(s, len, 0);
    int head = 0;      /* 1 while reading the "INSERT [modifiers] [INTO]" that precedes an INSERT's table */
    bool first_word = true;

    while (i < len && !r->bad) {
        char c = s[i];
        if (c == '\'') {
            for (i++; i < len; i++) {
                if (escapes && s[i] == '\\') { i++; continue; }
                if (s[i] == '\'') {
                    if (i + 1 < len && s[i + 1] == '\'') { i++; continue; }
                    i++;
                    break;
                }
            }
            i = t2s_ref_gap(s, len, i);
            continue;
        }
        if (c == '@') {                     /* a variable, not a name of ours */
            while (i < len && s[i] == '@') i++;
            if (i < len && s[i] == '\'') continue;
            for (;;) {
                bool bt, over = false;
                size_t j = t2s_ref_part(s, len, i, escapes, part[0], &bt, &over);
                if (j == i) { while (j < len && t2s_name_char((unsigned char) s[j])) j++; }
                i = j;
                if (i < len && s[i] == '.') { i++; continue; }
                break;
            }
            i = t2s_ref_gap(s, len, i);
            continue;
        }
        if (c == '`' || c == '"' || t2s_name_char((unsigned char) c)) {
            int nparts = 0;
            bool backticked = false, overlong = false;
            size_t j = t2s_ref_part(s, len, i, escapes, part[0], &backticked, &overlong);
            if (j == i) {                    /* a number */
                while (i < len && t2s_name_char((unsigned char) s[i])) i++;
                i = t2s_ref_gap(s, len, i);
                continue;
            }
            nparts = 1;
            bool bare_first = (c != '`' && c != '"');
            i = t2s_ref_gap(s, len, j);
            while (i < len && s[i] == '.') {
                size_t k = t2s_ref_gap(s, len, i + 1);
                bool bt = false;
                int slot = nparts < T2S_REF_PARTS ? nparts : T2S_REF_PARTS - 1;
                size_t m = k;
                /* after a dot even a run of digits can be part of a name */
                while (m < len && t2s_name_char((unsigned char) s[m]) && isdigit((unsigned char) s[m])) m++;
                size_t e = t2s_ref_part(s, len, k, escapes, part[slot], &bt, &overlong);
                if (e == k) { i = m > k ? t2s_ref_gap(s, len, m) : k; break; }
                backticked = bt;
                if (nparts < T2S_REF_PARTS) nparts++;
                i = t2s_ref_gap(s, len, e);
            }
            bool called = i < len && s[i] == '(';
            if (head) {
                if (nparts == 1 && bare_first &&
                    (strcasecmp(part[0], "LOW_PRIORITY") == 0 || strcasecmp(part[0], "DELAYED") == 0 ||
                     strcasecmp(part[0], "HIGH_PRIORITY") == 0 || strcasecmp(part[0], "IGNORE") == 0 ||
                     strcasecmp(part[0], "INTO") == 0))
                    continue;
                head = 0;
                called = false;              /* the table an INSERT writes: "t (a, b)" is a column list */
            } else if (first_word && nparts == 1 && bare_first && strcasecmp(part[0], "INSERT") == 0 && !called) {
                head = 1;
                first_word = false;
                continue;
            }
            first_word = false;
            if (overlong) { r->bad = true; return; }
            t2s_refs_add(r, called, backticked, part, nparts);
            continue;
        }
        i = t2s_ref_gap(s, len, i + 1);
    }
}

FRACTAL_EXPORT bool
fractal_t2s_references_init(UDF_INIT *initid, UDF_ARGS *args, char *message)
{
    if (args->arg_count != 1) {
        SFS_INIT_ERROR(message, "fractal_t2s_references(sql): expected 1 argument, got %u", args->arg_count);
        return true;
    }
    args->arg_type[0] = STRING_RESULT;
    return str_out_generic_init(initid, message, 2 * T2S_REF_OUT_MAX);
}

FRACTAL_EXPORT void
fractal_t2s_references_deinit(UDF_INIT *initid) { str_out_generic_deinit(initid); }

FRACTAL_EXPORT char *
fractal_t2s_references(UDF_INIT *initid, UDF_ARGS *args, char *result,
                       unsigned long *length, char *is_null, char *error)
{
    str_out_ctx *so = (str_out_ctx *) initid->ptr;
    t2s_refs r = { NULL, 0, 0, 0, false };
    (void) result;

    if (args->args[0] == NULL) { *is_null = 1; return NULL; }
    if (args->lengths[0] > FRACTAL_T2S_MAX_SQL_BYTES) { *error = 1; return NULL; }
    t2s_refs_put(&r, "[", 1);
    /* Read both ways a string literal can end (with and without backslash escapes, the server's
     * NO_BACKSLASH_ESCAPES mode), so that neither reading can hide a name. */
    t2s_list_references(args->args[0], args->lengths[0], true, &r);
    t2s_list_references(args->args[0], args->lengths[0], false, &r);
    t2s_refs_put(&r, "]", 1);
    if (r.bad) { free(r.s); *is_null = 1; return NULL; }
    char *s = str_out_set(so, r.s, r.len, length);
    free(r.s);
    if (s == NULL) { *error = 1; return NULL; }
    *is_null = 0;
    return s;
}

FRACTAL_EXPORT bool
fractal_t2s_check_allowlist_init(UDF_INIT *initid, UDF_ARGS *args, char *message)
{
    if (args->arg_count != 1 && args->arg_count != 2) {
        SFS_INIT_ERROR(message,
            "fractal_t2s_check_allowlist(sql [, to_be_run]): expected 1 or 2 arguments, got %u", args->arg_count);
        return true;
    }
    args->arg_type[0] = STRING_RESULT;
    if (args->arg_count == 2) args->arg_type[1] = INT_RESULT;
    return str_out_generic_init(initid, message, 1024);
}

FRACTAL_EXPORT void
fractal_t2s_check_allowlist_deinit(UDF_INIT *initid) { str_out_generic_deinit(initid); }

/* Functions a generated SELECT/INSERT/UPDATE must not call. The leading-keyword
 * check alone cannot tell SELECT 1 from SELECT fractal_audit_log(...): a
 * function is legal in any expression list. Scans identifiers followed by '('
 * outside quotes and comments and rejects those whose lower-cased name starts
 * with a denied prefix. Returns the denied name through *which (static). */
static const char *const t2s_denied_call_prefixes[] = {
    "fractal_audit_log", "fractal_ledger_", "fractal_lock_destructive",
    "fractal_store_", "fractal_diversify_", "fractal_feedback_report",
    "fractal_isolate_background", "fractal_sql_agent", "fractal_agent_",
    "fractal_vectorizer_", "fractal_daemon_config_set",
    "fractal_config_set", "fractal_config_reset", "fractal_session_close",
    "fractal_agent_partial_fail", "fractal_index_",
    "load_file", "sleep", "benchmark", "get_lock", "release_lock",
    "sys_exec", "sys_eval", "master_pos_wait", "master_gtid_wait",
    NULL
};

/* The position after the comment at `i`, or `i` when there is no comment
 * there. The comment forms are the ones the server has: a block comment,
 * a "#" line comment, and a "--" line comment -- which needs the
 * whitespace after it, exactly as the server requires. That last rule
 * matters in both directions: "--x" is not a comment, so the scan must
 * keep looking at what follows it ("SELECT 1--SLEEP(5)" is
 * "1 - (-SLEEP(5))" to the server, and SLEEP(5) really is called). */
static unsigned long
t2s_skip_comment_at(const char *sql, unsigned long len, unsigned long i)
{
    if (i + 1 < len && sql[i] == '/' && sql[i + 1] == '*') {
        i += 2;
        while (i + 1 < len && !(sql[i] == '*' && sql[i + 1] == '/')) i++;
        return (i + 1 < len) ? i + 2 : len;
    }
    if (i < len && sql[i] == '#') {
        while (i < len && sql[i] != '\n') i++;
        return i;
    }
    if (i + 1 < len && sql[i] == '-' && sql[i + 1] == '-' &&
        (i + 2 >= len || sql[i + 2] == ' ' || sql[i + 2] == '\t' ||
         sql[i + 2] == '\n' || sql[i + 2] == '\r')) {
        while (i < len && sql[i] != '\n') i++;
        return i;
    }
    return i;
}

/* The position of the next non-whitespace, non-comment byte at or after
 * `i`. Used between a name and its opening parenthesis: the server does
 * not care whether "SLEEP" and "(" are separated by a space or by a
 * comment. */
static unsigned long
t2s_skip_ws_comments_at(const char *sql, unsigned long len, unsigned long i)
{
    for (;;) {
        unsigned long before = i;
        while (i < len && (sql[i] == ' ' || sql[i] == '\t' ||
                           sql[i] == '\n' || sql[i] == '\r')) i++;
        {
            unsigned long j = t2s_skip_comment_at(sql, len, i);
            if (j == i) break;
            i = j;
        }
        if (i == before) break;
    }
    return i;
}

/* MariaDB's SQL: backslash escapes in strings, and the comment forms are -- followed by whitespace, #, and block comments. */
#define T2S_DIALECT_CALCITE 0

/* The functions that reach the model: also refused, under auto_execute = "strict", in a statement that is to be run. */
static const char *const t2s_model_call_prefixes[] = {
    "fractal_reason", "fractal_embed", "fractal_t2s_generate", "fractal_t2s_review", NULL
};

static bool
t2s_has_denied_call(const char *sql, unsigned long len, const char *const *prefixes, const char **which)
{
    unsigned long i = 0;
    while (i < len) {
        char c = sql[i];
        if (c == '\'' || c == '"' || c == '`') {
            /* A single-quoted token is a string. A double-quoted or back-tick token can be an IDENTIFIER, and an
             * identifier followed by "(" is a function call: "sleep"(1) (a quoted name in Druid SQL, or in MariaDB
             * with ANSI_QUOTES) and `sleep`(1) (MariaDB) both call SLEEP. So read the name, and check it when a
             * parenthesis follows. */
            char q = c; char qname[64]; unsigned long qn = 0; i++;
            while (i < len) {
                if (sql[i] == '\\' && q != '`' && !T2S_DIALECT_CALCITE) { if (i + 1 < len) i += 2; else i++; continue; }
                if (sql[i] == q) { if (i + 1 < len && sql[i + 1] == q) { if (qn + 1 < sizeof qname) qname[qn++] = q; i += 2; continue; } break; }
                if (q != '\'' && qn + 1 < sizeof qname) qname[qn++] = (char) ((sql[i] >= 'A' && sql[i] <= 'Z') ? sql[i] + 32 : sql[i]);
                i++;
            }
            i++;
            if (q != '\'') {
                unsigned long j = t2s_skip_ws_comments_at(sql, len, i);
                qname[qn] = '\0';
                if (j < len && sql[j] == '(') {
                    for (int k = 0; prefixes[k] != NULL; k++) {
                        if (strncmp(qname, prefixes[k], strlen(prefixes[k])) == 0) {
                            *which = prefixes[k];
                            return true;
                        }
                    }
                }
            }
            continue;
        }
        if (c == '#' || (c == '-' && i + 1 < len && sql[i + 1] == '-')) {
            /* The comment forms the server has, and no others: a "--"
             * that is not followed by whitespace is not a comment, and
             * the text after it is still code the server will run. */
            unsigned long j = t2s_skip_comment_at(sql, len, i);
            if (j == i) { i++; continue; }
            i = j;
            continue;
        }
        if (c == '/' && i + 1 < len && sql[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(sql[i] == '*' && sql[i + 1] == '/')) i++;
            i += 2;
            continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            char name[64];
            unsigned long n = 0;
            /* The name is read with the comments skipped: the server
             * strips them, so a name split by a block comment is still
             * that name to the server (SLE<comment>EP is SLEEP), and a
             * scan that stopped at the comment would miss the call. */
            for (;;) {
                while (i < len && ((sql[i] >= 'a' && sql[i] <= 'z') || (sql[i] >= 'A' && sql[i] <= 'Z') ||
                                   (sql[i] >= '0' && sql[i] <= '9') || sql[i] == '_' || sql[i] == '$')) {
                    if (n + 1 < sizeof name) name[n++] = (char) ((sql[i] >= 'A' && sql[i] <= 'Z') ? sql[i] + 32 : sql[i]);
                    i++;
                }
                {
                    unsigned long j = t2s_skip_comment_at(sql, len, i);
                    if (j == i) break;
                    i = j;
                }
            }
            name[n] = '\0';
            /* The opening parenthesis may be separated from the name by
             * whitespace or by a comment; the server does not care
             * which. */
            unsigned long j = t2s_skip_ws_comments_at(sql, len, i);
            if (j < len && sql[j] == '(') {
                for (int k = 0; prefixes[k] != NULL; k++) {
                    size_t pl = strlen(prefixes[k]);
                    if (strncmp(name, prefixes[k], pl) == 0) {
                        *which = prefixes[k];
                        return true;
                    }
                }
            }
            continue;
        }
        i++;
    }
    return false;
}

FRACTAL_EXPORT char *
fractal_t2s_check_allowlist(UDF_INIT *initid, UDF_ARGS *args, char *result,
                            unsigned long *length, char *is_null, char *error)
{
    str_out_ctx *so = (str_out_ctx *) initid->ptr;
    const char *sql;
    unsigned long sqllen;
    char buf[1024];
    char errbuf[MYSQL_ERRMSG_SIZE];
    int  n;
    int  n_stmts;
    const char *kw;
    bool select_only;
    bool ok;
    (void) result;

    if (args->args[0] == NULL) { *is_null = 1; return NULL; }
    sql    = args->args[0];
    sqllen = args->lengths[0];
    if (sqllen > FRACTAL_T2S_MAX_SQL_BYTES) { *error = 1; return NULL; }

    if (!ensure_env_config(errbuf)) { *error = 1; return NULL; }

    /* Read the allowlist mode under the load lock and keep a COPY.
     * g_cfg.allowed_statements is rewritten in place by a concurrent
     * apply_provider, so reading it unlocked could see a half-written
     * value (and the mode decides whether an UPDATE is accepted at
     * all). */
    {
        char mode[24];
        load_lock();
        snprintf(mode, sizeof mode, "%s", g_cfg.allowed_statements);
        load_unlock();
        select_only = (strcmp(mode, "select_insert_update") != 0);
    }

    if (t2s_has_exec_comment(sql, sqllen)) {
        n = snprintf(buf, sizeof buf,
            "versioned (slash-star-bang) and optimizer-hint (slash-star-plus) "
            "comments are not allowed: the server executes their contents");
        goto reject;
    }

    n_stmts = t2s_count_statements(sql, sqllen);
    if (n_stmts == 0) {
        n = snprintf(buf, sizeof buf, "SQL is empty");
        goto reject;
    }
    if (n_stmts != 1) {
        n = snprintf(buf, sizeof buf,
            "expected exactly one SQL statement, found %d. "
            "fractal_text_to_sql only returns a single statement", n_stmts);
        goto reject;
    }

    kw = t2s_classify_leading_stmt(sql, sqllen);
    if (kw == NULL) {
        n = snprintf(buf, sizeof buf, "SQL does not parse: malformed WITH clause");
        goto reject;
    }

    ok = select_only ? (strcmp(kw, "SELECT") == 0)
                      : (strcmp(kw, "SELECT") == 0 || strcmp(kw, "INSERT") == 0 || strcmp(kw, "UPDATE") == 0);
    if (!ok) {
        n = snprintf(buf, sizeof buf,
            "statement type \"%s\" is not permitted. "
            "FRACTALSQL_TEXT_TO_SQL_ALLOWED_STATEMENTS is set to \"%s\"",
            kw, select_only ? "select" : "select_insert_update");
        goto reject;
    }

    {
        const char *denied = NULL;
        if (t2s_has_denied_call(sql, sqllen, t2s_denied_call_prefixes, &denied)) {
            n = snprintf(buf, sizeof buf,
                "statement calls %s(...), a function that changes state or "
                "reaches outside the database, which generated SQL may not do", denied);
            goto reject;
        }
    }

    if (args->arg_count == 2 && args->args[1] != NULL && *(long long *) args->args[1] != 0) {
        char mode[8];
        const char *model = NULL;
        load_lock();
        snprintf(mode, sizeof mode, "%s", g_cfg.auto_execute);
        load_unlock();
        if (strcmp(mode, "strict") == 0 && t2s_has_denied_call(sql, sqllen, t2s_model_call_prefixes, &model)) {
            n = snprintf(buf, sizeof buf,
                "statement calls %s(...), which calls the model; auto_execute = \"strict\" does not permit that "
                "in a statement to be run", model);
            goto reject;
        }
    }

    if (t2s_has_into_outfile(sql, sqllen)) {
        n = snprintf(buf, sizeof buf,
            "statement embeds INTO OUTFILE/DUMPFILE, which writes to the "
            "filesystem and is never permitted regardless of "
            "FRACTALSQL_TEXT_TO_SQL_ALLOWED_STATEMENTS");
        goto reject;
    }

    *is_null = 1;
    return NULL;

reject:
    if (n < 0) n = 0;
    char *s = str_out_set(so, buf, (size_t) (n < (int) sizeof buf ? n : (int) sizeof buf - 1), length);
    if (s == NULL) { *error = 1; return NULL; }
    *is_null = 0;
    return s;
}
