# j2s Public API Reference (release 1.0)

All public declarations are exposed through `#include "j2s.h"`, which includes `"j2s_types.h"` and `"j2s_json.h"`.

- **Primary API (`include/j2s.h`, `j2s_*` functions)**: `const`-correct, unified `j2s_err_t` return codes, explicit `size_t` lengths, per-call `j2s_parse_err_t` diagnostics, and streaming buffer support.
- **Legacy Compatibility API (`include/j2s_compat.h`, opt-in)**: exact legacy-j2s signatures and macros, kept out of the default public surface; legacy sources keep compiling by adding one `#include "j2s_compat.h"` line.

## 1. Error Codes (`j2s_err_t`)

| Constant | Value | Meaning |
| :--- | ---: | :--- |
| `J2S_OK` | `0` | Operation succeeded |
| `J2S_ERR_PARAM` | `-1` | `NULL` required pointer, invalid option value, or uninitialized context |
| `J2S_ERR_PARSE` | `-2` | Malformed JSON input or unknown struct/field name |
| `J2S_ERR_IO` | `-3` | File `open`, `fstat`, `read`, `write`, `fsync`, or `rename` failure |
| `J2S_ERR_NOMEM` | `-4` | Memory allocation failure (heap, arena, or custom hook) |
| `J2S_ERR_DEPTH` | `-5` | JSON or struct/array/pointer recursion exceeded `max_depth` |
| `J2S_ERR_SCHEMA` | `-6` | Invalid descriptor table, cyclic struct graph, or missing default schema |
| `J2S_ERR_RANGE` | `-7` | Integer overflow, out-of-bounds `@<name>_index`, or unknown enum in `strict_mode` |
| `J2S_ERR_CACHE` | `-8` | Binary cache magic, version, `auth_data`, `struct_name`, or record budget mismatch |
| `J2S_ERR_TYPE` | `-9` | Incompatible JSON value type for target C member in `strict_mode` |
| `J2S_ERR_ALIAS` | `-10` | Duplicate dynamic pointer registration (aliasing across tracked slots) |

Use `const char *j2s_strerror(j2s_err_t err)` to obtain a static ASCII description for any error code.

## 2. Context Lifecycle & Configuration (primary API)

```c
j2s_err_t j2s_validate_schema(const j2s_schema_t *schema);
j2s_err_t j2s_ctx_init(j2s_ctx *ctx, const j2s_schema_t *schema, int root_struct_index);
void      j2s_ctx_deinit(j2s_ctx *ctx);

j2s_err_t j2s_set_alloc_hooks(j2s_ctx *ctx, const j2s_alloc_hooks_t *hooks);
j2s_err_t j2s_set_float_mode(j2s_ctx *ctx, j2s_float_mode_t mode);
j2s_err_t j2s_set_max_depth(j2s_ctx *ctx, uint16_t max_depth);
void      j2s_set_strict_mode(j2s_ctx *ctx, bool strict);
void      j2s_set_format_json(j2s_ctx *ctx, bool format);
void      j2s_set_dump_desc(j2s_ctx *ctx, bool dump_desc);
void      j2s_set_dump_enums(j2s_ctx *ctx, bool dump_enums);
void      j2s_set_manage_data(j2s_ctx *ctx, bool manage);

j2s_err_t              j2s_last_error(const j2s_ctx *ctx);
const j2s_parse_err_t *j2s_last_parse_error(const j2s_ctx *ctx);
void                   j2s_free_str(char *str);
void                   j2s_set_log_handler(j2s_log_fn fn, void *user);
void                   j2s_set_log_level(j2s_log_level_t min_level);
```

- `j2s_ctx_init`: Validates `schema`, sets `root_index` (`root_struct_index >= 0 ? root_struct_index : schema->root_index`), sets defaults (`manage_data = true`, `float_mode = J2S_FLOAT_LEGACY`, `max_depth = 64`), and synchronously builds all O(1) runtime hash tables (`ctx->priv`).
- `j2s_set_max_depth`: Accepts `[1, 256]` (`J2S_MIN_MAX_DEPTH..J2S_MAX_MAX_DEPTH`); returns `J2S_ERR_PARAM` for `0` or `> 256`.
- `j2s_set_format_json`, `j2s_set_dump_desc`, `j2s_set_dump_enums`, `j2s_set_manage_data`: Configure default formatting, `@desc` / `@enum` emission, and dynamic pointer tracking flags before sharing `ctx` across threads. (Direct struct fields on `j2s_ctx` remain writable for compatibility.)
- `j2s_set_alloc_hooks`: Configures custom `alloc_fn`/`free_fn` for dynamic struct member buffers. Both `alloc_fn` and `free_fn` must be provided together (or `NULL` to reset to default). Returns `J2S_ERR_PARAM` if `ctx` currently holds live tracked allocations, preventing allocator/deallocator mismatch.
- `j2s_last_error` / `j2s_last_parse_error`: Read `_Thread_local` error state for the calling thread. **The `ctx` parameter is ignored** (`(void)ctx`), so passing `NULL` or a different `ctx` always returns the calling thread's most recent error code / parse diagnostic. All `j2s_err_t`-returning APIs update TLS error state consistently.
- **Diagnostics & Logging**: Library warning/error paths route through `j2s_set_log_handler()` / `j2s_set_log_level()` (defaulting to `stderr` at `J2S_LOG_WARN`, or `J2S_LOG_DEBUG` when `J2S_DEBUG` is set). Call `j2s_set_log_level(J2S_LOG_NONE)` to silence all library `stderr` output, or install a custom callback before spawning worker threads.

## 3. Serialization, Deserialization, Query & Cache (primary API)

```c
/* Struct -> JSON (streaming, zero intermediate DOM) */
j2s_err_t j2s_dump_to_buf(const j2s_ctx *ctx, const char *struct_name,
                          const void *struct_ptr, const j2s_dump_opts_t *opts,
                          j2s_buf_t *out_buf);
char     *j2s_dump_ex(const j2s_ctx *ctx, const char *struct_name,
                      const void *struct_ptr, const j2s_dump_opts_t *opts,
                      size_t *out_len);
char     *j2s_dump(const j2s_ctx *ctx, const void *root_ptr, size_t *out_len);
char     *j2s_template_dump(const j2s_ctx *ctx, const char *struct_name,
                            const j2s_dump_opts_t *opts, size_t *out_len);

/* JSON -> Struct (transactional dynamic pointer replacement) */
j2s_err_t j2s_apply_str_ex(j2s_ctx *ctx, const char *struct_name,
                           const char *json, size_t len, void *struct_ptr,
                           j2s_parse_err_t *err);
j2s_err_t j2s_apply_str(j2s_ctx *ctx, const char *json, size_t len,
                        void *root_ptr, j2s_parse_err_t *err);
j2s_err_t j2s_apply_file(j2s_ctx *ctx, const char *struct_name,
                         const char *path, void *struct_ptr,
                         j2s_parse_err_t *err);

/* Sub-JSON Query Projection */
j2s_err_t j2s_query_str(const j2s_ctx *ctx, const char *struct_name,
                        const char *query_json, size_t len,
                        const void *struct_ptr, char **out_json,
                        size_t *out_len, j2s_parse_err_t *err);
char     *j2s_query_ex(const j2s_ctx *ctx, const char *query, size_t len,
                       const void *ptr, const j2s_dump_opts_t *opts,
                       j2s_parse_err_t *err);

/* Enum Metadata Export */
j2s_json_t *j2s_enums_to_json(const j2s_ctx *ctx);

/* Hardened Atomic Binary Struct Cache */
j2s_err_t j2s_cache_save(const j2s_ctx *ctx, const char *struct_name,
                         const char *cache_path, const void *struct_ptr,
                         const void *auth, size_t auth_len);
j2s_err_t j2s_cache_load(j2s_ctx *ctx, const char *struct_name,
                         const char *cache_path, void *struct_ptr,
                         const void *auth, size_t auth_len);
```

- Pass `struct_name = NULL` to target `ctx->root_index`.
- Pass `len = 0` to `j2s_apply_str*` / `j2s_query_str` / `j2s_query_ex` when the input string is NUL-terminated (`strlen` is computed automatically; callers passing non-NUL-terminated buffer slices must reject `len == 0` themselves). In contrast, `j2s_json_parse()` treats `len` as exact and returns `J2S_ERR_PARSE` when `len == 0`.
- `j2s_apply_str*` populates `err` (`code`, `offset`, `line`, `col`, `msg`) on syntax, depth, strict type, and range errors (including orphan `<name>_len` rejection), returning immediately on streaming type/range errors without building a full DOM.
- `j2s_query_ex` mirrors `j2s_dump_ex`: it returns a `malloc`-backed JSON string (or `NULL` on error, setting TLS error state and optional `err`) and honors per-call `opts`.
- `out_len` (when non-`NULL`) receives the exact JSON byte length **excluding** the trailing NUL terminator.
- **Environment Variables (`J2S_CACHE`, `J2S_NO_CACHE`)**: `j2s_apply_file()` (and `j2s_json_file_to_struct()`) perform transparent binary struct caching **only** when `J2S_CACHE` is set to a non-empty path prefix and `J2S_NO_CACHE` is unset. `J2S_NO_CACHE` (set to any value, including empty) disables transparent caching even if `J2S_CACHE` is set. `j2s_apply_str_ex()` never reads these variables or touches the filesystem. **Thread-safety caveat**: internal lookups use `getenv()`, which is not thread-safe with concurrent `setenv()`/`unsetenv()` calls in other threads; configure environment variables before spawning worker threads.

## 4. Buffer & Memory Ownership Contract

1. **Returned Strings & `j2s_buf_t` Ownership**:
   - Every `char *` returned by `j2s_dump*`, `j2s_template_dump`, `j2s_query_str`, `j2s_query_ex`, `j2s_json_print`, `j2s_dump_struct*`, and `j2s_query_struct` is allocated with standard `malloc`/`realloc` -- **never** `ctx->hooks` -- so callers may always release it with either `j2s_free_str(s)` or standard `free(s)`.
   - `j2s_dump_to_buf` appends formatted JSON onto a caller-initialized `j2s_buf_t` (`j2s_buf_init(&buf)`), using `opts` when non-`NULL` or `ctx` defaults otherwise. On failure, `out_buf->len` is rolled back to its pre-call position (and NUL-terminated if capacity exists); call `j2s_buf_free(&buf)` when finished or `j2s_buf_steal(&buf, &len)` to detach the `char *`.
   - **Zero-Heap Fixed Buffer Sink (`j2s_buf_init_fixed`)**: Initialize a `j2s_buf_t` over caller-owned storage via `j2s_buf_init_fixed(&buf, storage, cap)` to serialize directly into a stack or static buffer with zero heap allocations. If output would exceed `cap` (including the trailing NUL), writes fail cleanly and set `buf.failed = true` without reallocating. Do not call `j2s_buf_steal` or pass the caller-owned storage to `free()`.
2. **Struct Dynamic Member Ownership (`manage_data`)**:
   - Allocator precedence for dynamic struct members (`char *`, `T *`, `char **`, `T (*)[K]`):
     1. `ctx->hooks.alloc_fn` / `ctx->hooks.free_fn` if configured via `j2s_set_alloc_hooks`;
     2. User-overridden weak symbols `j2s_alloc_data` / `j2s_release_data` if linked;
     3. Default `calloc` / `free`.
   - Each tracked slot records the exact `(free_fn, free_user)` used at allocation time.
   - Pointer aliasing across two tracked struct members/slots is prohibited (`J2S_ERR_ALIAS`).

## 5. Embedded JSON Kernel (`include/j2s_json.h`)

```c
j2s_err_t   j2s_json_parse(const char *input, size_t len, uint16_t max_depth,
                           j2s_json_doc_t **out_doc, j2s_parse_err_t *err);
j2s_json_t *j2s_json_doc_root(const j2s_json_doc_t *doc);
void        j2s_json_free(j2s_json_doc_t *doc);

j2s_err_t   j2s_json_print_to_buf(const j2s_json_t *node, bool pretty,
                                  j2s_float_mode_t fmode, j2s_buf_t *out_buf);
char       *j2s_json_print(const j2s_json_t *node, bool pretty,
                           j2s_float_mode_t fmode, size_t *out_len);

void        j2s_buf_init_fixed(j2s_buf_t *buf, char *storage, size_t cap);

j2s_json_t *j2s_json_obj_get(j2s_arena_t *arena, j2s_json_t *obj, const char *key);
j2s_json_t *j2s_json_arr_get(j2s_arena_t *arena, j2s_json_t *arr, uint32_t idx);
```

- Input lengths exceeding `J2S_MAX_INPUT_SIZE` (`64 MiB`) or documents exceeding `J2S_MAX_JSON_NODES` (`4M` nodes) fail cleanly with `J2S_ERR_PARAM` / `J2S_ERR_NOMEM` without integer overflow.
- All nodes inside a `j2s_json_doc_t` live in contiguous 8-byte-aligned arena chunks and are freed in O(chunks) by a single `j2s_json_free(doc)`. Every node records its parent `owned_arena` pointer (allowing `j2s_json_from_struct` on non-root sub-objects), while `owns_arena` is `true` **only** on standalone DOM roots created via `j2s_struct_to_json`, `j2s_struct_to_template_json`, `j2s_enums_to_json`, or `j2s_json_create_standalone`. Calling `j2s_json_node_free()` on a non-owning node (including `j2s_json_doc_root(doc)`) is a safe no-op.

## 6. Thread-Safety & Lock-Ordering Contract

- **Initialization & Configuration**: `j2s_ctx_init` / `j2s_init` and all `j2s_set_*` setters must complete **before** sharing `ctx` across threads.
- **Concurrent Read-Only Operations (`const j2s_ctx *`)**: `j2s_dump*`, `j2s_query_str`, `j2s_template_dump`, and `j2s_cache_save` are 100% lock-free and never write to `ctx`. Per-thread error state (`j2s_last_error`, `j2s_last_parse_error`) resides in `_Thread_local` storage.
- **Concurrent Mutating Operations (`j2s_apply_*`, `j2s_cache_load`)**: Multiple threads may share a single `j2s_ctx` concurrently **provided each thread operates on its own separate C struct instance**.
- **Internal Lock Protocol (`track.lock`)**:
  - `j2s_ctx` contains at most one internal `atomic_flag` spinlock (`rt->track.lock`) with a 64-spin `sched_yield()` backoff.
  - The spinlock protects **only** in-memory hash-slot probing, insertion, tombstoning, and pre-allocated table pointer swaps.
  - User `alloc_fn`/`free_fn` hooks, weak `j2s_alloc_data`/`j2s_release_data` overrides, hash-table resize `calloc`/`free`, and `MSG`/`WARN`/`ERR` logging execute **strictly outside** `track.lock`, making re-entrant hook callbacks deadlock-free.
- **Teardown**: `j2s_ctx_deinit` / `j2s_deinit` requires external synchronization (all worker threads using `ctx` must have joined first).
