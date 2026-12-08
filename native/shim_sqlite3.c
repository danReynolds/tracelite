/*
 * shim_sqlite3.c — tracelite's libsqlite3 ABI shim.
 *
 * Goal: expose the full libsqlite3 ABI to clients (drift, sqlite_async,
 * package:sqlite3, …) while wrapping the calls we trace with timing.
 *
 * Approach (macOS / Linux):
 *   - The shim dlopen's the real libsqlite3 at first use.
 *   - For each *wrapped* function: define our own symbol; the body
 *     resolves the real implementation via cached dlsym() and times the
 *     call.
 *   - For *unwrapped* functions: rely on the platform link strategy so
 *     untraced symbols are still resolvable from this shim's handle
 *     (re-export on macOS, libsqlite3 dependency lookup on Linux).
 *
 * Embedded mode:
 *   - Defining TRACELITE_SQLITE3_EMBEDDED builds the same wrappers into a
 *     library that also contains SQLite itself. The SQLite amalgamation must
 *     be compiled with wrapped public symbols renamed to tlt_sqlite3_*.
 *   - In that mode wrappers call the renamed tlt_sqlite3_* functions directly
 *     instead of resolving the next libsqlite3 image.
 *
 * Build (macOS):
 *   cc -dynamiclib -flat_namespace ... -o libsqlite_traced.dylib
 *      -reexport_library /usr/lib/libsqlite3.tbd  (or similar)
 *
 * Build (Linux):
 *   gcc -shared -fPIC ... -o libsqlite_traced.so
 *       -Wl,--no-as-needed -lsqlite3
 *
 * Windows note:
 *   A LoadLibrary/GetProcAddress resolver is not enough on its own.
 *   package:sqlite3 resolves SQLite symbols from sqlite_traced.dll, and
 *   Windows does not re-export dependency symbols from that handle. Use the
 *   embedded build plan so sqlite_traced.dll exports the full sqlite3 ABI from
 *   a SQLite amalgamation, or ship a full forwarding DLL.
 *
 * Loading from Dart:
 *   package:sqlite3 native hooks can be configured with
 *   `source: system, name: sqlite_traced`, and this repo copies the shim
 *   to the platform resolver name (`libsqlite_traced.dylib` on macOS,
 *   `libsqlite_traced.so` on Linux, or `sqlite_traced.dll` on Windows) before
 *   traced peer runs.
 */

#include "tracelite_runtime.h"
#include "builtin_spans.g.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>

#ifndef TRACELITE_SQLITE3_EMBEDDED
#include <dlfcn.h>
#endif

#if defined(_WIN32)
#define TLT_SQLITE_API __declspec(dllexport)
#else
#define TLT_SQLITE_API
#endif

/* Forward declare types as opaque pointers, matching the SQLite ABI. */
typedef void sqlite3;
typedef void sqlite3_stmt;

/* ---------------------------------------------------------------------------
 * Real libsqlite3 symbol resolver.
 *
 * Our shim is linked with `-Wl,-reexport-lsqlite3`, so libsqlite3's
 * symbols are reachable from this dylib. To call the real symbol from
 * within our wrapper (without recursing into ourselves), we use
 * `dlsym(RTLD_NEXT, ...)` which searches subsequently-loaded libraries
 * — the reexported libsqlite3 is among them.
 *
 * Resolution is cached per-symbol via a static pointer, so the first
 * call pays for `dlsym` (~tens of ns) and subsequent calls just load
 * the cached pointer.
 * ------------------------------------------------------------------------- */

#ifndef TRACELITE_SQLITE_PRODUCER_NAME
#ifdef TRACELITE_SQLITE3_EMBEDDED
#define TRACELITE_SQLITE_PRODUCER_NAME "libresqlite"
#else
#define TRACELITE_SQLITE_PRODUCER_NAME "libsqlite_traced"
#endif
#endif

#ifndef TRACELITE_SQLITE3_EMBEDDED
#define REAL_SYMBOL_NAME(SYM) #SYM
#define REAL_SYMBOL_SCOPE RTLD_NEXT
#endif

#ifdef TRACELITE_SQLITE3_EMBEDDED
int tlt_sqlite3_open(const char*, sqlite3**);
int tlt_sqlite3_open_v2(const char*, sqlite3**, int, const char*);
int tlt_sqlite3_close(sqlite3*);
int tlt_sqlite3_close_v2(sqlite3*);
int tlt_sqlite3_prepare_v3(sqlite3*, const char*, int, unsigned int,
                           sqlite3_stmt**, const char**);
int tlt_sqlite3_prepare_v2(sqlite3*, const char*, int, sqlite3_stmt**,
                           const char**);
int tlt_sqlite3_step(sqlite3_stmt*);
int tlt_sqlite3_reset(sqlite3_stmt*);
int tlt_sqlite3_finalize(sqlite3_stmt*);
int tlt_sqlite3_bind_int64(sqlite3_stmt*, int, long long);
int tlt_sqlite3_bind_int(sqlite3_stmt*, int, int);
int tlt_sqlite3_bind_null(sqlite3_stmt*, int);
int tlt_sqlite3_bind_double(sqlite3_stmt*, int, double);
int tlt_sqlite3_bind_text(sqlite3_stmt*, int, const char*, int, void*);
int tlt_sqlite3_bind_blob(sqlite3_stmt*, int, const void*, int, void*);
int tlt_sqlite3_bind_blob64(sqlite3_stmt*, int, const void*, uint64_t, void*);
int tlt_sqlite3_clear_bindings(sqlite3_stmt*);
int tlt_sqlite3_column_count(sqlite3_stmt*);
int tlt_sqlite3_column_int(sqlite3_stmt*, int);
long long tlt_sqlite3_column_int64(sqlite3_stmt*, int);
double tlt_sqlite3_column_double(sqlite3_stmt*, int);
const unsigned char* tlt_sqlite3_column_text(sqlite3_stmt*, int);
const void* tlt_sqlite3_column_blob(sqlite3_stmt*, int);
int tlt_sqlite3_column_bytes(sqlite3_stmt*, int);
int tlt_sqlite3_exec(sqlite3*, const char*, void*, void*, char**);
int tlt_sqlite3_wal_checkpoint_v2(sqlite3*, const char*, int, int*, int*);
int tlt_sqlite3_changes(sqlite3*);
int tlt_sqlite3_total_changes(sqlite3*);
long long tlt_sqlite3_last_insert_rowid(sqlite3*);
int tlt_sqlite3_errcode(sqlite3*);
const char* tlt_sqlite3_errmsg(sqlite3*);

#define RESOLVE_REAL(SYM, TYPE) TYPE _real = (TYPE)tlt_##SYM
#else
#define RESOLVE_REAL(SYM, TYPE)                                             \
  static _Atomic(uintptr_t) _real_ptr = 0;                                  \
  TYPE _real = (TYPE)atomic_load_explicit(&_real_ptr, memory_order_acquire);\
  if (!_real) {                                                             \
    void* _resolved = dlsym(REAL_SYMBOL_SCOPE, REAL_SYMBOL_NAME(SYM));      \
    if (!_resolved) {                                                       \
      fprintf(stderr,                                                       \
              "tracelite shim: dlsym(\"%s\") failed: %s\n",                \
              REAL_SYMBOL_NAME(SYM), dlerror());                            \
    } else {                                                                \
      atomic_store_explicit(&_real_ptr, (uintptr_t)_resolved,               \
                            memory_order_release);                          \
      _real = (TYPE)_resolved;                                              \
    }                                                                       \
  }
#endif

/* ---------------------------------------------------------------------------
 * Self-attach to TRACELITE_REGION and cached shim configuration.
 * ------------------------------------------------------------------------- */

enum {
  TLT_SQL_CAPTURE_FINGERPRINT = 0,
  TLT_SQL_CAPTURE_RAW = 1,
  TLT_SQL_CAPTURE_REDACTED = 2,
};

static _Atomic(int) g_env_initialized = 0;
static _Atomic(int) g_sql_capture_mode = TLT_SQL_CAPTURE_FINGERPRINT;
static _Atomic(int) g_shim_detail_coarse = 0;
static _Atomic(int) g_auto_attach_attempted = 0;

static int truthy_env_value(const char* value) {
  if (!value || !*value) return 0;
  return strcmp(value, "0") != 0 &&
         strcmp(value, "false") != 0 &&
         strcmp(value, "FALSE") != 0 &&
         strcmp(value, "no") != 0 &&
         strcmp(value, "NO") != 0;
}

static void init_shim_env_once(void) {
  if (atomic_load_explicit(&g_env_initialized, memory_order_acquire)) return;
  const char* capture = getenv("TRACELITE_SQL_CAPTURE");
  const char* raw_sql = getenv("TRACELITE_RAW_SQL");
  int mode = TLT_SQL_CAPTURE_FINGERPRINT;
  if (truthy_env_value(raw_sql) || (capture && strcmp(capture, "raw") == 0)) {
    mode = TLT_SQL_CAPTURE_RAW;
  } else if (capture && strcmp(capture, "redacted") == 0) {
    mode = TLT_SQL_CAPTURE_REDACTED;
  }
  const char* detail = getenv("TRACELITE_SHIM_DETAIL");
  int coarse = (detail && strcmp(detail, "coarse") == 0) ? 1 : 0;

  atomic_store_explicit(&g_sql_capture_mode, mode, memory_order_relaxed);
  atomic_store_explicit(&g_shim_detail_coarse, coarse, memory_order_relaxed);
  atomic_store_explicit(&g_env_initialized, 1, memory_order_release);
}

static inline int shim_detail_is_coarse(void) {
  return atomic_load_explicit(&g_shim_detail_coarse, memory_order_relaxed) != 0;
}

static inline int ensure_attached(void) {
  if (atomic_load_explicit((_Atomic(int)*)&tlt_active, memory_order_acquire)) {
    init_shim_env_once();
    if (tlt_current_track_id() >= 0) return 1;
    return tlt_register_producer(TLT_TRACK_KIND_C_THREAD,
                                 TRACELITE_SQLITE_PRODUCER_NAME, "main") >= 0;
  }
  if (!atomic_load_explicit(&g_auto_attach_attempted, memory_order_acquire)) {
    atomic_store_explicit(&g_auto_attach_attempted, 1, memory_order_release);
    init_shim_env_once();
    if (tlt_attach(NULL) == 0) {
      return tlt_register_producer(TLT_TRACK_KIND_C_THREAD,
                                   TRACELITE_SQLITE_PRODUCER_NAME, "main") >= 0;
    }
  }
  return 0;
}

/* ---------------------------------------------------------------------------
 * Wrapped functions.
 *
 * Note: opaque pointer types (sqlite3*, sqlite3_stmt*) aren't dereferenced
 * here; we just forward them. We use void* as their type since we don't
 * need the real sqlite3.h to forward-declare structs.
 * ------------------------------------------------------------------------- */

static uint64_t pack_f64(double value) {
  uint64_t bits = 0;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static int sql_capture_mode(void) {
  init_shim_env_once();
  return atomic_load_explicit(&g_sql_capture_mode, memory_order_relaxed);
}

static void sqlfp_emit(char c, char* out, size_t out_cap, size_t* out_len,
                       uint64_t* hash, int* last_space) {
  if (c == ' ') {
    if (*out_len == 0 || *last_space) return;
    *last_space = 1;
  } else {
    *last_space = 0;
  }

  *hash ^= (uint8_t)c;
  *hash *= 1099511628211ull;

  if (*out_len + 1 < out_cap) {
    out[*out_len] = c;
    (*out_len)++;
    out[*out_len] = '\0';
  }
}

static void sqlfp_emit_literal(char* out, size_t out_cap, size_t* out_len,
                               uint64_t* hash, int* last_space) {
  sqlfp_emit('?', out, out_cap, out_len, hash, last_space);
}

static int is_identifier_char(unsigned char c) {
  return isalnum(c) || c == '_';
}

static int token_is_literal_keyword(const char* token, size_t len) {
  return (len == 4 && memcmp(token, "NULL", 4) == 0) ||
         (len == 4 && memcmp(token, "TRUE", 4) == 0) ||
         (len == 5 && memcmp(token, "FALSE", 5) == 0);
}

static size_t bounded_cstr_len(const char* value, size_t max_len) {
  size_t len = 0;
  while (len < max_len && value[len] != '\0') len++;
  return len;
}

static uint32_t intern_fingerprinted_sql(const char* sql, int nByte) {
  if (!sql) return 0xFFFFFFFFu;

  size_t len = nByte < 0 ? strlen(sql) : (size_t)nByte;
  size_t nul = bounded_cstr_len(sql, len);
  len = nul < len ? nul : len;

  int mode = sql_capture_mode();
  if (mode == TLT_SQL_CAPTURE_RAW) {
    return tlt_intern_string(sql, (uint32_t)len);
  }
  if (mode == TLT_SQL_CAPTURE_REDACTED) {
    static const char redacted[] = "<sql:redacted>";
    return tlt_intern_string(redacted, (uint32_t)(sizeof(redacted) - 1));
  }

  char normalized[512];
  size_t out_len = 0;
  normalized[0] = '\0';
  uint64_t hash = 1469598103934665603ull;
  int last_space = 0;

  for (size_t i = 0; i < len;) {
    unsigned char c = (unsigned char)sql[i];

    if (isspace(c)) {
      sqlfp_emit(' ', normalized, sizeof(normalized), &out_len, &hash,
                 &last_space);
      i++;
      continue;
    }

    if (c == '-' && i + 1 < len && sql[i + 1] == '-') {
      i += 2;
      while (i < len && sql[i] != '\n' && sql[i] != '\r') i++;
      sqlfp_emit(' ', normalized, sizeof(normalized), &out_len, &hash,
                 &last_space);
      continue;
    }

    if (c == '/' && i + 1 < len && sql[i + 1] == '*') {
      i += 2;
      while (i + 1 < len && !(sql[i] == '*' && sql[i + 1] == '/')) i++;
      i = i + 1 < len ? i + 2 : len;
      sqlfp_emit(' ', normalized, sizeof(normalized), &out_len, &hash,
                 &last_space);
      continue;
    }

    if ((c == 'x' || c == 'X') && i + 1 < len && sql[i + 1] == '\'') {
      i += 2;
      while (i < len) {
        if (sql[i] == '\'') {
          if (i + 1 < len && sql[i + 1] == '\'') {
            i += 2;
            continue;
          }
          i++;
          break;
        }
        i++;
      }
      sqlfp_emit_literal(normalized, sizeof(normalized), &out_len, &hash,
                         &last_space);
      continue;
    }

    if (c == '\'') {
      i++;
      while (i < len) {
        if (sql[i] == '\'') {
          if (i + 1 < len && sql[i + 1] == '\'') {
            i += 2;
            continue;
          }
          i++;
          break;
        }
        i++;
      }
      sqlfp_emit_literal(normalized, sizeof(normalized), &out_len, &hash,
                         &last_space);
      continue;
    }

    /* Quoted identifiers ("col", `tbl`, [col]) are schema names, not
     * literal values — preserve their uppercased identifier text so
     * distinct tables/columns do not collide into the same fingerprint. */
    if (c == '"' || c == '`') {
      char quote = (char)c;
      i++;
      while (i < len) {
        if (sql[i] == quote) {
          if (i + 1 < len && sql[i + 1] == quote) {
            sqlfp_emit(quote, normalized, sizeof(normalized), &out_len, &hash,
                       &last_space);
            i += 2;
            continue;
          }
          i++;
          break;
        }
        sqlfp_emit((char)toupper((unsigned char)sql[i]), normalized,
                   sizeof(normalized), &out_len, &hash, &last_space);
        i++;
      }
      continue;
    }

    if (c == '[') {
      i++;
      while (i < len && sql[i] != ']') {
        sqlfp_emit((char)toupper((unsigned char)sql[i]), normalized,
                   sizeof(normalized), &out_len, &hash, &last_space);
        i++;
      }
      if (i < len) i++;
      continue;
    }

    if (isdigit(c)) {
      i++;
      while (i < len && (isalnum((unsigned char)sql[i]) || sql[i] == '.' ||
                         sql[i] == '_' || sql[i] == '+' || sql[i] == '-')) {
        i++;
      }
      sqlfp_emit_literal(normalized, sizeof(normalized), &out_len, &hash,
                         &last_space);
      continue;
    }

    if (c == '?' || c == ':' || c == '@' || c == '$') {
      i++;
      while (i < len && is_identifier_char((unsigned char)sql[i])) i++;
      sqlfp_emit_literal(normalized, sizeof(normalized), &out_len, &hash,
                         &last_space);
      continue;
    }

    if (isalpha(c) || c == '_') {
      char token[96];
      size_t token_len = 0;
      while (i < len && is_identifier_char((unsigned char)sql[i])) {
        if (token_len + 1 < sizeof(token)) {
          token[token_len++] = (char)toupper((unsigned char)sql[i]);
        }
        i++;
      }
      if (token_is_literal_keyword(token, token_len)) {
        sqlfp_emit_literal(normalized, sizeof(normalized), &out_len, &hash,
                           &last_space);
      } else {
        for (size_t j = 0; j < token_len; j++) {
          sqlfp_emit(token[j], normalized, sizeof(normalized), &out_len, &hash,
                     &last_space);
        }
      }
      continue;
    }

    sqlfp_emit((char)c, normalized, sizeof(normalized), &out_len, &hash,
               &last_space);
    i++;
  }

  while (out_len > 0 && normalized[out_len - 1] == ' ') {
    out_len--;
    normalized[out_len] = '\0';
  }

  hash = 1469598103934665603ull;
  for (size_t j = 0; j < out_len; j++) {
    hash ^= (uint8_t)normalized[j];
    hash *= 1099511628211ull;
  }

  char label[640];
  int written = snprintf(label, sizeof(label), "sqlfp:v1:%016llx:%s",
                         (unsigned long long)hash, normalized);
  if (written < 0) return 0xFFFFFFFFu;
  size_t label_len = (size_t)written;
  if (label_len >= sizeof(label)) label_len = sizeof(label) - 1;
  return tlt_intern_string(label, (uint32_t)label_len);
}

/* sqlite3_open(filename, ppDb) */
typedef int (*open_t)(const char*, sqlite3**);
TLT_SQLITE_API int sqlite3_open(const char* filename, sqlite3** ppDb) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_open, open_t);
  if (!_real) return -1;
  if (!traced) return _real(filename, ppDb);

  uint32_t filename_id = filename
      ? tlt_intern_string(filename, (uint32_t)strlen(filename))
      : 0xFFFFFFFFu;
  uint64_t begin_args[1] = { filename_id };
  tlt_begin(SPAN_SQLITE3_OPEN, begin_args, 1);
  int rc = _real(filename, ppDb);
  uint64_t end_args[2] = {
      ppDb ? (uint64_t)(uintptr_t)*ppDb : 0,
      (uint64_t)(uint32_t)rc,
  };
  tlt_end(SPAN_SQLITE3_OPEN, end_args, 2);
  return rc;
}

/* sqlite3_open_v2(filename, ppDb, flags, vfs) */
typedef int (*open_v2_t)(const char*, sqlite3**, int, const char*);
TLT_SQLITE_API int sqlite3_open_v2(const char* filename, sqlite3** ppDb,
                                   int flags, const char* vfs) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_open_v2, open_v2_t);
  if (!_real) return -1;
  if (!traced) return _real(filename, ppDb, flags, vfs);

  uint32_t filename_id = filename
      ? tlt_intern_string(filename, (uint32_t)strlen(filename))
      : 0xFFFFFFFFu;
  uint32_t vfs_id = vfs ? tlt_intern_string(vfs, (uint32_t)strlen(vfs)) : 0xFFFFFFFFu;
  uint64_t begin_args[3] = { filename_id, (uint64_t)(uint32_t)flags, vfs_id };
  tlt_begin(SPAN_SQLITE3_OPEN_V2, begin_args, 3);
  int rc = _real(filename, ppDb, flags, vfs);
  uint64_t end_args[2] = {
      ppDb ? (uint64_t)(uintptr_t)*ppDb : 0,
      (uint64_t)(uint32_t)rc,
  };
  tlt_end(SPAN_SQLITE3_OPEN_V2, end_args, 2);
  return rc;
}

/* sqlite3_close / sqlite3_close_v2 */
typedef int (*close_t)(sqlite3*);
TLT_SQLITE_API int sqlite3_close(sqlite3* db) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_close, close_t);
  if (!_real) return -1;
  if (!traced) return _real(db);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)db };
  tlt_begin(SPAN_SQLITE3_CLOSE, begin_args, 1);
  int rc = _real(db);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_CLOSE, end_args, 1);
  return rc;
}

TLT_SQLITE_API int sqlite3_close_v2(sqlite3* db) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_close_v2, close_t);
  if (!_real) return -1;
  if (!traced) return _real(db);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)db };
  tlt_begin(SPAN_SQLITE3_CLOSE_V2, begin_args, 1);
  int rc = _real(db);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_CLOSE_V2, end_args, 1);
  return rc;
}

/* sqlite3_prepare_v3(db, zSql, nByte, prepFlags, ppStmt, pzTail) */
typedef int (*prepare_v3_t)(sqlite3*, const char*, int, unsigned int,
                             sqlite3_stmt**, const char**);
TLT_SQLITE_API int sqlite3_prepare_v3(sqlite3* db, const char* zSql,
                                      int nByte, unsigned int prepFlags,
                                      sqlite3_stmt** ppStmt,
                                      const char** pzTail) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_prepare_v3, prepare_v3_t);
  if (!_real) return -1;
  if (!traced) return _real(db, zSql, nByte, prepFlags, ppStmt, pzTail);

  uint32_t sql_id = 0xFFFFFFFFu;
  if (zSql) {
    sql_id = intern_fingerprinted_sql(zSql, nByte);
  }

  uint64_t begin_args[3] = { (uint64_t)(uintptr_t)db, sql_id, prepFlags };
  tlt_begin(SPAN_SQLITE3_PREPARE_V3, begin_args, 3);
  int rc = _real(db, zSql, nByte, prepFlags, ppStmt, pzTail);
  uint64_t end_args[2] = {
      ppStmt ? (uint64_t)(uintptr_t)*ppStmt : 0,
      (uint64_t)(uint32_t)rc,
  };
  tlt_end(SPAN_SQLITE3_PREPARE_V3, end_args, 2);
  return rc;
}

/* sqlite3_prepare_v2(db, zSql, nByte, ppStmt, pzTail) */
typedef int (*prepare_v2_t)(sqlite3*, const char*, int, sqlite3_stmt**,
                             const char**);
TLT_SQLITE_API int sqlite3_prepare_v2(sqlite3* db, const char* zSql,
                                      int nByte, sqlite3_stmt** ppStmt,
                                      const char** pzTail) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_prepare_v2, prepare_v2_t);
  if (!_real) return -1;
  if (!traced) return _real(db, zSql, nByte, ppStmt, pzTail);

  uint32_t sql_id = 0xFFFFFFFFu;
  if (zSql) {
    sql_id = intern_fingerprinted_sql(zSql, nByte);
  }
  uint64_t begin_args[2] = { (uint64_t)(uintptr_t)db, sql_id };
  tlt_begin(SPAN_SQLITE3_PREPARE_V2, begin_args, 2);
  int rc = _real(db, zSql, nByte, ppStmt, pzTail);
  uint64_t end_args[2] = {
      ppStmt ? (uint64_t)(uintptr_t)*ppStmt : 0,
      (uint64_t)(uint32_t)rc,
  };
  tlt_end(SPAN_SQLITE3_PREPARE_V2, end_args, 2);
  return rc;
}

/* sqlite3_step(stmt) */
typedef int (*step_t)(sqlite3_stmt*);
TLT_SQLITE_API int sqlite3_step(sqlite3_stmt* stmt) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_step, step_t);
  if (!_real) return -1;
  if (!traced) return _real(stmt);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)stmt };
  tlt_begin(SPAN_SQLITE3_STEP, begin_args, 1);
  int rc = _real(stmt);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_STEP, end_args, 1);
  return rc;
}

/* sqlite3_reset(stmt) */
typedef int (*reset_t)(sqlite3_stmt*);
TLT_SQLITE_API int sqlite3_reset(sqlite3_stmt* stmt) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_reset, reset_t);
  if (!_real) return -1;
  if (!traced) return _real(stmt);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)stmt };
  tlt_begin(SPAN_SQLITE3_RESET, begin_args, 1);
  int rc = _real(stmt);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_RESET, end_args, 1);
  return rc;
}

/* sqlite3_finalize(stmt) */
typedef int (*finalize_t)(sqlite3_stmt*);
TLT_SQLITE_API int sqlite3_finalize(sqlite3_stmt* stmt) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_finalize, finalize_t);
  if (!_real) return -1;
  if (!traced) return _real(stmt);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)stmt };
  tlt_begin(SPAN_SQLITE3_FINALIZE, begin_args, 1);
  int rc = _real(stmt);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_FINALIZE, end_args, 1);
  return rc;
}

/* sqlite3_bind_int64(stmt, idx, value) */
typedef int (*bind_int64_t)(sqlite3_stmt*, int, long long);
TLT_SQLITE_API int sqlite3_bind_int64(sqlite3_stmt* stmt, int idx,
                                      long long value) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_bind_int64, bind_int64_t);
  if (!_real) return -1;
  if (!traced || shim_detail_is_coarse()) return _real(stmt, idx, value);

  uint64_t begin_args[3] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx,
                              (uint64_t)value };
  tlt_begin(SPAN_SQLITE3_BIND_INT64, begin_args, 3);
  int rc = _real(stmt, idx, value);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_BIND_INT64, end_args, 1);
  return rc;
}

/* sqlite3_bind_int(stmt, idx, value) */
typedef int (*bind_int_t)(sqlite3_stmt*, int, int);
TLT_SQLITE_API int sqlite3_bind_int(sqlite3_stmt* stmt, int idx, int value) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_bind_int, bind_int_t);
  if (!_real) return -1;
  if (!traced || shim_detail_is_coarse()) return _real(stmt, idx, value);

  uint64_t begin_args[3] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx,
                              (uint64_t)(int64_t)value };
  tlt_begin(SPAN_SQLITE3_BIND_INT, begin_args, 3);
  int rc = _real(stmt, idx, value);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_BIND_INT, end_args, 1);
  return rc;
}

/* sqlite3_bind_null(stmt, idx) */
typedef int (*bind_null_t)(sqlite3_stmt*, int);
TLT_SQLITE_API int sqlite3_bind_null(sqlite3_stmt* stmt, int idx) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_bind_null, bind_null_t);
  if (!_real) return -1;
  if (!traced || shim_detail_is_coarse()) return _real(stmt, idx);

  uint64_t begin_args[2] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx };
  tlt_begin(SPAN_SQLITE3_BIND_NULL, begin_args, 2);
  int rc = _real(stmt, idx);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_BIND_NULL, end_args, 1);
  return rc;
}

/* sqlite3_bind_double(stmt, idx, value) */
typedef int (*bind_double_t)(sqlite3_stmt*, int, double);
TLT_SQLITE_API int sqlite3_bind_double(sqlite3_stmt* stmt, int idx,
                                       double value) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_bind_double, bind_double_t);
  if (!_real) return -1;
  if (!traced || shim_detail_is_coarse()) return _real(stmt, idx, value);

  uint64_t begin_args[3] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx,
                              pack_f64(value) };
  tlt_begin(SPAN_SQLITE3_BIND_DOUBLE, begin_args, 3);
  int rc = _real(stmt, idx, value);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_BIND_DOUBLE, end_args, 1);
  return rc;
}

/* sqlite3_bind_text(stmt, idx, text, nByte, destructor) */
typedef int (*bind_text_t)(sqlite3_stmt*, int, const char*, int, void*);
TLT_SQLITE_API int sqlite3_bind_text(sqlite3_stmt* stmt, int idx,
                                     const char* text, int nByte,
                                     void* destructor) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_bind_text, bind_text_t);
  if (!_real) return -1;
  if (!traced || shim_detail_is_coarse()) {
    return _real(stmt, idx, text, nByte, destructor);
  }

  int len = nByte < 0 && text ? (int)strlen(text) : (nByte < 0 ? 0 : nByte);
  uint64_t begin_args[3] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx,
                              (uint64_t)len };
  tlt_begin(SPAN_SQLITE3_BIND_TEXT, begin_args, 3);
  int rc = _real(stmt, idx, text, nByte, destructor);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_BIND_TEXT, end_args, 1);
  return rc;
}

/* sqlite3_bind_blob / sqlite3_bind_blob64 */
typedef int (*bind_blob_t)(sqlite3_stmt*, int, const void*, int, void*);
TLT_SQLITE_API int sqlite3_bind_blob(sqlite3_stmt* stmt, int idx,
                                     const void* blob, int nByte,
                                     void* destructor) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_bind_blob, bind_blob_t);
  if (!_real) return -1;
  if (!traced || shim_detail_is_coarse()) {
    return _real(stmt, idx, blob, nByte, destructor);
  }

  uint64_t begin_args[3] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx,
                              (uint64_t)(uint32_t)(nByte < 0 ? 0 : nByte) };
  tlt_begin(SPAN_SQLITE3_BIND_BLOB, begin_args, 3);
  int rc = _real(stmt, idx, blob, nByte, destructor);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_BIND_BLOB, end_args, 1);
  return rc;
}

typedef int (*bind_blob64_t)(sqlite3_stmt*, int, const void*, uint64_t, void*);
TLT_SQLITE_API int sqlite3_bind_blob64(sqlite3_stmt* stmt, int idx,
                                       const void* blob, uint64_t nByte,
                                       void* destructor) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_bind_blob64, bind_blob64_t);
  if (!_real) return -1;
  if (!traced || shim_detail_is_coarse()) {
    return _real(stmt, idx, blob, nByte, destructor);
  }

  uint64_t begin_args[3] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx,
                              nByte };
  tlt_begin(SPAN_SQLITE3_BIND_BLOB, begin_args, 3);
  int rc = _real(stmt, idx, blob, nByte, destructor);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_BIND_BLOB, end_args, 1);
  return rc;
}

/* sqlite3_clear_bindings(stmt) */
typedef int (*clear_bindings_t)(sqlite3_stmt*);
TLT_SQLITE_API int sqlite3_clear_bindings(sqlite3_stmt* stmt) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_clear_bindings, clear_bindings_t);
  if (!_real) return -1;
  if (!traced || shim_detail_is_coarse()) return _real(stmt);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)stmt };
  tlt_begin(SPAN_SQLITE3_CLEAR_BINDINGS, begin_args, 1);
  int rc = _real(stmt);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_CLEAR_BINDINGS, end_args, 1);
  return rc;
}

/* Column accessors */
typedef int (*column_count_t)(sqlite3_stmt*);
TLT_SQLITE_API int sqlite3_column_count(sqlite3_stmt* stmt) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_column_count, column_count_t);
  if (!_real) return 0;
  if (!traced || shim_detail_is_coarse()) return _real(stmt);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)stmt };
  tlt_begin(SPAN_SQLITE3_COLUMN_COUNT, begin_args, 1);
  int result = _real(stmt);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)result };
  tlt_end(SPAN_SQLITE3_COLUMN_COUNT, end_args, 1);
  return result;
}

typedef int (*column_int_t)(sqlite3_stmt*, int);
TLT_SQLITE_API int sqlite3_column_int(sqlite3_stmt* stmt, int idx) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_column_int, column_int_t);
  if (!_real) return 0;
  if (!traced || shim_detail_is_coarse()) return _real(stmt, idx);

  uint64_t begin_args[2] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx };
  tlt_begin(SPAN_SQLITE3_COLUMN_INT, begin_args, 2);
  int result = _real(stmt, idx);
  uint64_t end_args[1] = { (uint64_t)(int64_t)result };
  tlt_end(SPAN_SQLITE3_COLUMN_INT, end_args, 1);
  return result;
}

typedef long long (*column_int64_t)(sqlite3_stmt*, int);
TLT_SQLITE_API long long sqlite3_column_int64(sqlite3_stmt* stmt, int idx) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_column_int64, column_int64_t);
  if (!_real) return 0;
  if (!traced || shim_detail_is_coarse()) return _real(stmt, idx);

  uint64_t begin_args[2] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx };
  tlt_begin(SPAN_SQLITE3_COLUMN_INT64, begin_args, 2);
  long long result = _real(stmt, idx);
  uint64_t end_args[1] = { (uint64_t)result };
  tlt_end(SPAN_SQLITE3_COLUMN_INT64, end_args, 1);
  return result;
}

typedef double (*column_double_t)(sqlite3_stmt*, int);
TLT_SQLITE_API double sqlite3_column_double(sqlite3_stmt* stmt, int idx) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_column_double, column_double_t);
  if (!_real) return 0.0;
  if (!traced || shim_detail_is_coarse()) return _real(stmt, idx);

  uint64_t begin_args[2] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx };
  tlt_begin(SPAN_SQLITE3_COLUMN_DOUBLE, begin_args, 2);
  double result = _real(stmt, idx);
  uint64_t end_args[1] = { pack_f64(result) };
  tlt_end(SPAN_SQLITE3_COLUMN_DOUBLE, end_args, 1);
  return result;
}

typedef const unsigned char* (*column_text_t)(sqlite3_stmt*, int);
TLT_SQLITE_API const unsigned char* sqlite3_column_text(sqlite3_stmt* stmt,
                                                        int idx) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_column_text, column_text_t);
  if (!_real) return NULL;
  if (!traced || shim_detail_is_coarse()) return _real(stmt, idx);

  uint64_t begin_args[2] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx };
  tlt_begin(SPAN_SQLITE3_COLUMN_TEXT, begin_args, 2);
  const unsigned char* result = _real(stmt, idx);
  uint64_t len = result ? (uint64_t)strlen((const char*)result) : 0;
  uint64_t end_args[1] = { len };
  tlt_end(SPAN_SQLITE3_COLUMN_TEXT, end_args, 1);
  return result;
}

typedef const void* (*column_blob_t)(sqlite3_stmt*, int);
TLT_SQLITE_API const void* sqlite3_column_blob(sqlite3_stmt* stmt, int idx) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_column_blob, column_blob_t);
  if (!_real) return NULL;
  if (!traced || shim_detail_is_coarse()) return _real(stmt, idx);

  uint64_t begin_args[2] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx };
  tlt_begin(SPAN_SQLITE3_COLUMN_BLOB, begin_args, 2);
  const void* result = _real(stmt, idx);
  uint64_t end_args[1] = { result ? 1u : 0u };
  tlt_end(SPAN_SQLITE3_COLUMN_BLOB, end_args, 1);
  return result;
}

typedef int (*column_bytes_t)(sqlite3_stmt*, int);
TLT_SQLITE_API int sqlite3_column_bytes(sqlite3_stmt* stmt, int idx) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_column_bytes, column_bytes_t);
  if (!_real) return 0;
  if (!traced || shim_detail_is_coarse()) return _real(stmt, idx);

  uint64_t begin_args[2] = { (uint64_t)(uintptr_t)stmt, (uint64_t)(uint32_t)idx };
  tlt_begin(SPAN_SQLITE3_COLUMN_BYTES, begin_args, 2);
  int result = _real(stmt, idx);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)result };
  tlt_end(SPAN_SQLITE3_COLUMN_BYTES, end_args, 1);
  return result;
}

/* sqlite3_exec(db, sql, callback, ctx, errmsg) */
typedef int (*exec_t)(sqlite3*, const char*, void*, void*, char**);
TLT_SQLITE_API int sqlite3_exec(sqlite3* db, const char* sql, void* callback,
                                void* ctx, char** errmsg) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_exec, exec_t);
  if (!_real) return -1;
  if (!traced) return _real(db, sql, callback, ctx, errmsg);

  uint32_t sql_id = sql ? intern_fingerprinted_sql(sql, -1) : 0xFFFFFFFFu;
  uint64_t begin_args[2] = { (uint64_t)(uintptr_t)db, sql_id };
  tlt_begin(SPAN_SQLITE3_EXEC, begin_args, 2);
  int rc = _real(db, sql, callback, ctx, errmsg);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)rc };
  tlt_end(SPAN_SQLITE3_EXEC, end_args, 1);
  return rc;
}

#if !defined(TRACELITE_SQLITE3_EMBEDDED) || defined(TRACELITE_WRAP_WAL_CHECKPOINT_V2)
/* sqlite3_wal_checkpoint_v2(db, zDb, eMode, pnLog, pnCkpt) */
typedef int (*wal_checkpoint_v2_t)(sqlite3*, const char*, int, int*, int*);
TLT_SQLITE_API int sqlite3_wal_checkpoint_v2(sqlite3* db, const char* zDb,
                                             int eMode, int* pnLog,
                                             int* pnCkpt) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_wal_checkpoint_v2, wal_checkpoint_v2_t);
  if (!_real) return -1;
  if (!traced) return _real(db, zDb, eMode, pnLog, pnCkpt);

  uint32_t db_name_id =
      zDb ? tlt_intern_string(zDb, (uint32_t)strlen(zDb)) : 0xFFFFFFFFu;
  uint64_t begin_args[3] = {
      (uint64_t)(uintptr_t)db,
      db_name_id,
      (uint64_t)(uint32_t)eMode,
  };
  tlt_begin(SPAN_SQLITE3_WAL_CHECKPOINT_V2, begin_args, 3);
  int rc = _real(db, zDb, eMode, pnLog, pnCkpt);
  uint64_t end_args[3] = {
      (uint64_t)(uint32_t)rc,
      (uint64_t)(uint32_t)(pnLog ? *pnLog : -1),
      (uint64_t)(uint32_t)(pnCkpt ? *pnCkpt : -1),
  };
  tlt_end(SPAN_SQLITE3_WAL_CHECKPOINT_V2, end_args, 3);
  return rc;
}
#endif

typedef int (*changes_t)(sqlite3*);
TLT_SQLITE_API int sqlite3_changes(sqlite3* db) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_changes, changes_t);
  if (!_real) return 0;
  if (!traced) return _real(db);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)db };
  tlt_begin(SPAN_SQLITE3_CHANGES, begin_args, 1);
  int result = _real(db);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)result };
  tlt_end(SPAN_SQLITE3_CHANGES, end_args, 1);
  return result;
}

TLT_SQLITE_API int sqlite3_total_changes(sqlite3* db) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_total_changes, changes_t);
  if (!_real) return 0;
  if (!traced) return _real(db);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)db };
  tlt_begin(SPAN_SQLITE3_TOTAL_CHANGES, begin_args, 1);
  int result = _real(db);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)result };
  tlt_end(SPAN_SQLITE3_TOTAL_CHANGES, end_args, 1);
  return result;
}

typedef long long (*last_insert_rowid_t)(sqlite3*);
TLT_SQLITE_API long long sqlite3_last_insert_rowid(sqlite3* db) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_last_insert_rowid, last_insert_rowid_t);
  if (!_real) return 0;
  if (!traced) return _real(db);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)db };
  tlt_begin(SPAN_SQLITE3_LAST_INSERT_ROWID, begin_args, 1);
  long long result = _real(db);
  uint64_t end_args[1] = { (uint64_t)result };
  tlt_end(SPAN_SQLITE3_LAST_INSERT_ROWID, end_args, 1);
  return result;
}

typedef int (*errcode_t)(sqlite3*);
TLT_SQLITE_API int sqlite3_errcode(sqlite3* db) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_errcode, errcode_t);
  if (!_real) return 0;
  if (!traced) return _real(db);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)db };
  tlt_begin(SPAN_SQLITE3_ERRCODE, begin_args, 1);
  int result = _real(db);
  uint64_t end_args[1] = { (uint64_t)(uint32_t)result };
  tlt_end(SPAN_SQLITE3_ERRCODE, end_args, 1);
  return result;
}

typedef const char* (*errmsg_t)(sqlite3*);
TLT_SQLITE_API const char* sqlite3_errmsg(sqlite3* db) {
  int traced = ensure_attached();
  RESOLVE_REAL(sqlite3_errmsg, errmsg_t);
  if (!_real) return NULL;
  if (!traced) return _real(db);

  uint64_t begin_args[1] = { (uint64_t)(uintptr_t)db };
  tlt_begin(SPAN_SQLITE3_ERRMSG, begin_args, 1);
  const char* result = _real(db);
  uint32_t msg_id = result ? tlt_intern_string(result, (uint32_t)strlen(result)) : 0xFFFFFFFFu;
  uint64_t end_args[1] = { msg_id };
  tlt_end(SPAN_SQLITE3_ERRMSG, end_args, 1);
  return result;
}
