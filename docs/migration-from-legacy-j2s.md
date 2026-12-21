# Migration Guide: legacy j2s to 1.0.0

`j2s` 1.0.0 preserves legacy-j2s source compatibility through the opt-in `include/j2s_compat.h` header (a one-line `#include` addition for existing sources), while introducing a coherent `const`-correct primary API in `include/j2s.h` and removing the bundled `cJSON` fork. Compatibility is regression-tested two ways: the baseline suites (`tests/01..07`, `examples/01..99`) run against the primary API, and `tests/13_compat` exercises the legacy surface end-to-end.

## 1. Summary of Breaking & Behavioral Changes

1. **Regenerate `j2s_generated.h`**:
   - `j2s_obj` is now naturally 4-byte aligned (instead of `__attribute__((packed))`), descriptor `.name` fields (`j2s_obj`, `j2s_struct`, `j2s_enum`, `j2s_enum_value`) changed from inline `char name[64]` to `const char *name`, `num_elem` widened from `uint16_t` to `uint32_t`, `j2s_struct` gained `uint32_t struct_size`, and `j2s_ctx` descriptor table pointers (`objs`, `structs`, `enums`, `enum_values`, `descs`) are `const`-qualified. Re-run the 1.0 `j2s-parser` during your build as usual.
2. **Binary Struct Cache Format Invalidated (`JS2F` / `J2S2`)**:
   - Disk cache files written by the legacy engine are **not** compatible with 1.0.0 and will return `-1` / `J2S_ERR_CACHE`. Delete or regenerate cached files on upgrade.
3. **File Caching Is Strictly Opt-In**:
   - The legacy engine silently attempted to read/write `/var/cache/j2s-cache` and raw `j2s_ctx` memory images (unless `J2S_NO_CACHE` was set).
   - 1.0.0 removes the raw `j2s_ctx` pointer-image cache. Transparent struct caching inside `j2s_apply_file()` / `j2s_json_file_to_struct()` activates ONLY when the environment variable `J2S_CACHE` is explicitly set to a non-empty path prefix (and `J2S_NO_CACHE` is unset); cache files are then written as `<prefix>-<hash>-<basename>` (using an FNV-1a path hash so files with the same basename in different directories do not collide). With `J2S_CACHE` unset there is no default location and nothing is ever written.
   - The primary API `j2s_apply_str_ex()` never touches the filesystem. Explicit `j2s_cache_save()` / `j2s_cache_load()` (or the `j2s_save_cache` / `j2s_load_cache` compatibility macros) work with any caller-chosen path.
   - Passing `cache_path == NULL` to `j2s_cache_load` returns `J2S_ERR_PARAM` immediately (the compat wrapper `j2s_load_struct_cache` keeps the legacy `-1` return convention).
4. **DOM-Level Helpers Now Use `j2s_json_t *` Instead of `cJSON *`**:
   - `cJSON.h` and `cJSON_Utils.h` have been removed.
   - The 5 DOM-level functions (`j2s_struct_to_json`, `j2s_json_to_struct`, `j2s_json_from_struct`, `j2s_struct_to_template_json`, `j2s_enums_to_json`) remain available through the opt-in `include/j2s_compat.h` (with `j2s_enums_to_json` promoted to the primary `include/j2s.h`), returning/accepting `j2s_json_t *`. Free returned standalone root nodes with `j2s_json_node_free(node)` instead of `cJSON_Delete(node)` (never call `j2s_json_node_free` on `j2s_json_doc_root(doc)`; free parsed documents with `j2s_json_free(doc)`).
5. **Lossless 64-Bit Integers**:
   - `int64_t` and `uint64_t` values exceeding `2^53` now serialize as exact decimal integers rather than scientific-notation `double` approximations (e.g., `-361617201270` instead of `-3.61617e+11`).

## 2. Complete Legacy-to-1.0 Public Symbol Mapping

Every public function and macro from baseline `include/j2s.h` is accounted for below:

| Baseline Symbol | Where it lives in 1.0 | Recommended 1.0 Equivalent | Notes |
| :--- | :--- | :--- | :--- |
| `void j2s_init(j2s_ctx *ctx)` | **Promoted: `include/j2s.h` (primary)** | `j2s_ctx_init(&ctx, j2s_generated_schema(), -1)` | Auto-loads the parser-generated schema: `j2s_generated.h` emits a weak `_j2s_default_schema()` provider; without any generated header linked, `j2s_init` fails gracefully with TLS `J2S_ERR_SCHEMA` |
| `void j2s_deinit(j2s_ctx *ctx)` | **Promoted: `include/j2s.h` (primary)** | `j2s_ctx_deinit(&ctx)` | Releases runtime indices and all tracked `manage_data` allocations |
| `void *j2s_alloc_data(j2s_ctx *ctx, size_t size)` | **Promoted: `include/j2s.h` (primary)** | `j2s_set_alloc_hooks(&ctx, &hooks)` | Allocates and registers pointer in `ctx` tracker |
| `int j2s_add_data(j2s_ctx *ctx, void *ptr, bool freeable)` | **Promoted: `include/j2s.h` (primary)** | Automatic via transactional `apply` / `cache_load` | Returns `0` on success, `-1` on invalid args / `J2S_ERR_ALIAS` |
| `void j2s_release_data(j2s_ctx *ctx, void *ptr)` | **Promoted: `include/j2s.h` (primary)** | Managed automatically on `apply` / `j2s_ctx_deinit` | Untracks and frees `ptr` using its recorded `free_fn` |
| `int j2s_struct_size(j2s_ctx *ctx, int struct_index)` | `include/j2s_compat.h` (opt-in) | -- (compat-only; index-based) | O(1) lookup of unpadded struct size (legacy rule preserved) |
| `const char *j2s_type_name(j2s_type type)` | **Promoted: `include/j2s.h` (primary)** | `j2s_type_name(type)` | Returns `"int8_t"` .. `"bool"` (`"unknown"` on invalid enum value) |
| `void *j2s_read_file(const char *file, size_t *size)` | **Promoted: `include/j2s.h` (primary)** | `j2s_apply_file(&ctx, name, path, ptr, &err)` | Single-`open` + `fstat` TOCTOU-safe file reader (`malloc` buffer) |
| `int j2s_json_file_to_struct(j2s_ctx *ctx, const char *file, void *ptr)` | **Preserved (3 args)** (`include/j2s_compat.h`, opt-in) | `j2s_apply_file(&ctx, NULL, file, ptr, &err)` | Opt-in transparent cache when `J2S_CACHE` is set (see section 1.3); explicit `j2s_cache_save`/`j2s_cache_load` always available |
| `char *j2s_dump_struct(j2s_ctx *ctx, const char *name, void *ptr)` | **Preserved verbatim** (`include/j2s_compat.h`, opt-in) | `j2s_dump_ex(&ctx, name, ptr, &opts, &len)` | Direct streaming serializer; free result with `free()` or `j2s_free_str()` |
| `j2s_dump_root_struct(ctx, ptr)` *(macro)* | **Preserved verbatim** (`include/j2s_compat.h`, opt-in) | `j2s_dump(&ctx, ptr, &len)` | Expands to `j2s_dump_struct(ctx, NULL, ptr)` |
| `char *j2s_dump_template_struct(j2s_ctx *ctx, const char *name)` | **Preserved verbatim** (`include/j2s_compat.h`, opt-in) | `j2s_template_dump(&ctx, name, &opts, &len)` | Thread-safe (no global `j2s_template_dumping` flag) |
| `j2s_dump_template_root_struct(ctx)` *(macro)* | **Preserved verbatim** (`include/j2s_compat.h`, opt-in) | `j2s_template_dump(&ctx, NULL, &opts, &len)` | Expands to `j2s_dump_template_struct(ctx, NULL)` |
| `int j2s_modify_struct(j2s_ctx *ctx, const char *str, void *ptr)` | **Preserved (3 args)** (`include/j2s_compat.h`, opt-in) | `j2s_apply_str(&ctx, str, 0, ptr, &err)` | Named struct variant is `j2s_apply_str_ex` |
| `char *j2s_query_struct(j2s_ctx *ctx, const char *str, void *ptr)` | **Preserved (3 args)** (`include/j2s_compat.h`, opt-in) | `j2s_query_str(&ctx, NULL, str, 0, ptr, &out, &len, &err)` | Named struct variant is `j2s_query_str` |
| `char *j2s_dump_structs(j2s_ctx *ctx, j2s_struct_info *info)` | `include/j2s_compat.h` (opt-in) | -- (compat-only) | Streaming multi-struct object serializer |
| `int j2s_load_struct_cache(j2s_ctx *ctx, const char *cache_file, void *ptr, void *auth_data, int auth_size)` | **Preserved (5 args)** (`include/j2s_compat.h`, opt-in) | `j2s_cache_load(&ctx, NULL, cache_file, ptr, auth_data, auth_len)` | Returns `-1` when `cache_file == NULL`; atomic rollback on corrupt cache |
| `void j2s_save_struct_cache(j2s_ctx *ctx, const char *cache_file, void *ptr, void *auth_data, int auth_size)` | **Preserved (5 args)** (`include/j2s_compat.h`, opt-in) | `j2s_cache_save(&ctx, NULL, cache_file, ptr, auth_data, auth_len)` | Atomic `mkstemp` (`0600`) + `fsync` + `rename` |
| `j2s_load_cache(ctx, cache_file, ptr)` *(macro)* | **Preserved verbatim** (`include/j2s_compat.h`, opt-in) | `j2s_cache_load(&ctx, NULL, cache_file, ptr, NULL, 0)` | Expands to 5-arg `j2s_load_struct_cache(..., NULL, 0)` |
| `j2s_save_cache(ctx, cache_file, ptr)` *(macro)* | **Preserved verbatim** (`include/j2s_compat.h`, opt-in) | `j2s_cache_save(&ctx, NULL, cache_file, ptr, NULL, 0)` | Expands to 5-arg `j2s_save_struct_cache(..., NULL, 0)` |
| `void j2s_struct_to_cache(j2s_ctx *ctx, const char *name, int fd, void *ptr)` | **Preserved verbatim** (`include/j2s_compat.h`, opt-in) | `j2s_cache_save(...)` | Writes `J2S2` stream to open file descriptor `fd` |
| `int j2s_struct_from_cache(j2s_ctx *ctx, const char *name, int fd, void *ptr)` | **Preserved verbatim** (`include/j2s_compat.h`, opt-in) | `j2s_cache_load(...)` | Reads `J2S2` stream from `fd` with transactional rollback |
| `j2s_root_struct_to_cache(ctx, fd, ptr)` *(macro)* | **Preserved verbatim** (`include/j2s_compat.h`, opt-in) | `j2s_cache_save(&ctx, NULL, ...)` | Expands to `j2s_struct_to_cache(ctx, NULL, fd, ptr)` |
| `j2s_root_struct_from_cache(ctx, fd, ptr)` *(macro)* | **Preserved verbatim** (`include/j2s_compat.h`, opt-in) | `j2s_cache_load(&ctx, NULL, ...)` | Expands to `j2s_struct_from_cache(ctx, NULL, fd, ptr)` |
| `j2s_json_t *j2s_struct_to_json(j2s_ctx *ctx, const char *name, void *ptr)` | **Return type `cJSON*` -> `j2s_json_t*`** (`include/j2s_compat.h`, opt-in) | `j2s_dump_ex` / `j2s_json_parse` | Free returned root with `j2s_json_node_free()` |
| `j2s_json_t *j2s_struct_to_template_json(j2s_ctx *ctx, const char *name)` | **Return type `cJSON*` -> `j2s_json_t*`** (`include/j2s_compat.h`, opt-in) | `j2s_template_dump` | Free returned root with `j2s_json_node_free()` |
| `j2s_json_t *j2s_enums_to_json(const j2s_ctx *ctx)` | **Promoted: `include/j2s.h` (primary)** | `j2s_dump_opts_t.dump_enums = true` | Free returned root with `j2s_json_node_free()` |
| `int j2s_json_to_struct(j2s_ctx *ctx, j2s_json_t *json, const char *name, void *ptr)` | **Param `cJSON*` -> `j2s_json_t*`** (`include/j2s_compat.h`, opt-in) | `j2s_apply_str_ex` | Applies a parsed `j2s_json_t *` DOM node to struct |
| `int j2s_json_from_struct(j2s_ctx *ctx, j2s_json_t *json, const char *name, void *ptr)` | **Param `cJSON*` -> `j2s_json_t*`** (`include/j2s_compat.h`, opt-in) | `j2s_query_str` | Mutates `json` in place using its attached arena |
| `j2s_root_struct_to_json` / `j2s_root_struct_to_template_json` / `j2s_json_to_root_struct` / `j2s_json_from_root_struct` *(4 macros)* | **Preserved verbatim** (`include/j2s_compat.h`, opt-in) | 1.0 primary functions with `struct_name = NULL` | Operate on `j2s_json_t *` |
