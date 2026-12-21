# Changelog

## 1.0.0 - first public release (2026-12-23)

All notable changes to `j2s` are documented in this file.

### Added
- **Clean-Room Embedded JSON Kernel (`include/j2s_json.h`, `src/j2s_json.c`)**:
  - Arena-allocated DOM parser (`j2s_json_parse`) with line/column/offset diagnostics (`j2s_parse_err_t`), full UTF-8 and UTF-16 surrogate pair `\uXXXX` escape handling, lazy O(1) FNV-1a object hash indexing (`count > 8`), and 3-channel lossless numeric representation (`int64_t`, `uint64_t`, `double`).
  - Direct streaming JSON buffer writer (`j2s_buf_t`, `j2s_dump_to_buf`, `j2s_dump_ex`) eliminating intermediate DOM construction on serialization paths.
  - Configurable floating-point formatting (`J2S_FLOAT_LEGACY` `%1.6g` default parity vs. `J2S_FLOAT_SHORTEST` via a clean-room Schubfach shortest-roundtrip formatter) with C-locale decimal point guarantees (`strtod_l` plus an exact 0-ULP big-integer fallback and Clinger fast path), SWAR clean-ASCII string escaping, strict RFC 8259 UTF-8 validation, and zero-heap fixed-buffer output via `j2s_buf_init_fixed`.
  - DOM-bypassing streaming `j2s_apply_str` parser (automatic DOM fallback for `@<name>_index` sparse patches and shadowed duplicate keys) cutting `apply` peak heap by ~95% on `bench_cfg`, alongside tuned `estimate_dump_cap` (single-alloc `dump`) and retired-slot crediting in `j2s_txn_commit`.
- **Primary Public API (`include/j2s.h`, `include/j2s_types.h`)**:
  - Unified negative error enum (`j2s_err_t`: `J2S_OK`, `J2S_ERR_PARAM`, `J2S_ERR_PARSE`, `J2S_ERR_IO`, `J2S_ERR_NOMEM`, `J2S_ERR_DEPTH`, `J2S_ERR_SCHEMA`, `J2S_ERR_RANGE`, `J2S_ERR_CACHE`, `J2S_ERR_TYPE`, `J2S_ERR_ALIAS`) and `j2s_strerror()`.
  - Explicit schema validation and initialization (`j2s_validate_schema`, `j2s_ctx_init`, `j2s_ctx_deinit`), context setters (`j2s_set_format_json`, `j2s_set_dump_desc`, `j2s_set_dump_enums`, `j2s_set_manage_data`), `j2s_query_ex`, thread-local error queries (`j2s_last_error`, `j2s_last_parse_error`), custom struct-member allocator hooks (`j2s_set_alloc_hooks`), depth clamping (`j2s_set_max_depth` in `[1, 256]`), strict validation mode (`j2s_set_strict_mode`), and `j2s_free_str()`.
  - Hardened binary struct cache APIs (`j2s_cache_save`, `j2s_cache_load`) using the `JS2F`/`J2S2` format (`J2S_CACHE_STREAM_VER = 3` with `schema_magic`, endianness, and pointer-width validation).
- **Standalone Library, Meson Build System & CI Gates**:
  - Unified Meson build (`meson.build`, `meson_options.txt`, `tests/meson.build`, `examples/meson.build`, `bench/meson.build`, and `scripts/j2s_codegen.py`) building `libj2s` (static by default; shared/both supported with `--dynamic-list` ELF weak-interposition guard), `j2s-parser` (with `native: true` cross-build support), `pkg-config` (`j2s.pc`), isolated Meson subproject dependency/program overrides (`internal/common.h` kept out of public `include/`), all 30 test/example suites, and benchmark target.
  - `.github/workflows/ci.yml` (GCC/Clang `-Dwerror=true`, static + shared, install + `pkg-config` + `-std=c11 -Wpedantic -Werror` header check, ASan+UBSan, TSan), and `tools/verify_gates.sh`.
  - Multi-schema single-process support in `tools/parser.c` via `J2S_SCHEMA_FN` and weak `_j2s_default_schema` fallback in `libj2s`.
  - Schema-less `j2s-dump` is not installed by default (`tools/dump.c` remains available for build-time template generation paired with a generated `j2s_generated.h` and is compiled under `-Dwerror=true` by the template examples).
- **Configurable Diagnostic Logging & Native `J2S_TYPE_BOOL`**:
  - Added `J2S_TYPE_BOOL` (`13`, appended to `j2s_type` for backward compatibility) with normalized `0`/`1` storage and JSON `true`/`false` serialization.
  - Added `j2s_set_log_handler()` and `j2s_set_log_level()` (`J2S_LOG_DEBUG..J2S_LOG_NONE`) for routing or silencing library diagnostics, plus `j2s_json_new_bool()` / `j2s_json_set_bool()`.
- **Eight New Regression Suites (`tests/08..15`, including the legacy-compatibility, regression, and weak-hook suites)**:
  - `tests/08_json_kernel`, `tests/09_int64_float`, `tests/10_safety_bounds`, `tests/11_cache_robustness`, `tests/12_api_threads`, `tests/13_compat`, `tests/14_regressions`, and `tests/15_weak_hooks` (standalone weak `j2s_alloc_data`/`j2s_release_data` linkage suite).

### Changed
- **Immutable Descriptor Tables & Pure View Peeling**:
  - `j2s_ctx` descriptor pointers (`objs`, `structs`, `enums`, `enum_values`, `descs`) are now `const`-qualified; `tools/parser.c` emits `static const` tables using `offsetof`/`sizeof` and aligned `j2s_obj` entries.
  - Replaced in-place mutation of `ctx->objs` and global `j2s_template_dumping` state with stack-local `j2s_view_t` transitions (`view_peel_array`, `view_peel_dynamic`).
- **O(1) Precomputed Runtime Indices**:
  - `j2s_init` / `j2s_ctx_init` eagerly builds open-addressed FNV-1a lookup tables for struct names, per-struct fields, and bidirectional enum name/value mappings, plus an open-addressed pointer ownership table (`j2s_alloc_track_t`).
- **Opt-In Transparent File Cache (`J2S_CACHE`)**:
  - `j2s_json_file_to_struct` no longer writes silently to `/var/cache/j2s-cache` by default; transparent file caching activates only when `J2S_CACHE` is explicitly set in the environment (and `J2S_NO_CACHE` is unset) or via explicit `j2s_cache_save`/`j2s_cache_load` calls.

### Fixed
- **Thread Safety & Data Races (P1)**: Eliminated shared descriptor table writes and mutable `ctx` error fields; `const j2s_ctx *` operations are lock-free and verified race-free across 8 concurrent threads under ThreadSanitizer.
- **64-Bit Integer Precision Loss (P2)**: Full-range `int64_t` (`INT64_MIN..INT64_MAX`) and `uint64_t` (`0..UINT64_MAX`) roundtrip without `double` truncation.
- **String NUL-Termination, Ownership & Query Type Mismatches (P3)**: Fixed-length `char[N]` copies always NUL-terminate (`N - 1` payload bytes + `\0`); dynamic `char *` replacements participate in transactional ownership tracking; query projection safely replaces mismatched JSON node types in the arena DOM.
- **Binary Cache Bugs, Rollback & File TOCTOU (P4)**: Fixed `strncmp(...) != 0` record name checks, checked all `read`/`write` return counts, restored `NULL` pointer roundtrips (`is_null` flag), enforced atomic `mkstemp` (`0600`) + `fsync` + `rename` writes and single-`open(O_NOFOLLOW)` + `fstat` loads, added `auth_size`/record/byte budgets, and made `apply` + `cache_load` atomic on OOM or mid-stream corruption.
- **Negative Indexed-Array Underflow & Unbounded Recursion (P5)**: Negative and out-of-bounds `@<name>_index` entries log a warning and skip safely (or return `J2S_ERR_RANGE` in strict mode); recursion depth is bounded on every container, struct, array, and pointer step (including non-string values skipped on string slots).
- **Hardening & Review Fixes (C-01..03, M-01..05, N-01..05, G-01..02)**:
  - Rejected orphan `<name>_len` fields unconditionally (`J2S_ERR_RANGE` with atomic rollback) across streaming and all DOM apply loops while keeping query projection allowed.
  - Restored HOOK -> WEAK -> LIBC free-kind precedence in `j2s_add_data()` for strong `j2s_release_data` overrides.
  - Emitted target compile-time `sizeof(long)` type selection + `_Static_assert` in `tools/parser.c`, explicit file-scope `typedef` resolution, layout-sensitive runtime cache magic, and strict scalar `elem_size` / `len_index` / `struct_size` checks in `j2s_validate_schema()`.
  - Guarded all `double` -> `int64_t`/`uint64_t`/`float` casts against overflow/NaN/Inf (`J2S_ERR_RANGE`), returned immediately with located `j2s_parse_err_t` on streaming type/range errors without DOM fallback, decoupled `j2s_json_t.owns_arena` from arena membership, deduplicated shared 0-ULP float/UTF-8 helpers, and optimized dump/txn/cache/DOM-replace hot paths.

### Removed
- Removed bundled third-party `src/cJSON.c`, `src/cJSON_Utils.c`, `include/cJSON.h`, and `include/cJSON_Utils.h`.
- Removed the fragile raw `j2s_ctx` memory-image cache (`/var/cache/j2s-cache` raw pointer dump).

### Breaking & Migration Notes
- **Disk Cache Invalidation**: The binary cache format (`JS2F`/`J2S2`) is incompatible with legacy-j2s cache files; delete or regenerate any persisted legacy struct cache files when upgrading.
- **DOM Helper Types**: The 5 legacy DOM helpers (`j2s_struct_to_json`, `j2s_json_to_struct`, `j2s_json_from_struct`, `j2s_struct_to_template_json`, `j2s_enums_to_json`) remain available through the opt-in `include/j2s_compat.h` (with `j2s_enums_to_json` promoted to `include/j2s.h`), now operating on `j2s_json_t *` (freed via `j2s_json_node_free()`) instead of `cJSON *`.
- **Generated Headers**: Regenerate `j2s_generated.h` with the 1.0 `j2s-parser` to match the aligned `const` `j2s_obj`/`j2s_struct` layout. See `docs/migration-from-legacy-j2s.md` for the complete symbol mapping.
