# j2s Protocol, Descriptor Schema & Binary Cache Specification (release 1.0)

This document specifies the `j2s` (release 1.0) header reflection pipeline, descriptor schema layout, view-peeling state machine across all legal flag/type combinations, JSON mapping semantics, and the `JS2F`/`J2S2` binary struct cache wire format.

## 1. Build-Time Reflection Pipeline (`tools/parser.c`)

`j2s-parser` transforms a C header file into a self-contained C header (`j2s_generated.h`) containing `static const` descriptor tables:

1. **Preprocessing**: System `#include <...>` directives are stripped so standard library headers do not pollute reflection; `cc -E -C -P` expands macros and local `#include "..."` files while preserving `/* @desc: ... */` and `/* ... */` member comments.
2. **Parsing**: `tools/parser.c` extracts `typedef enum` constants, `typedef struct` definitions (including nested anonymous `union`/`struct` overlays), file-scope `typedef` scalar/array/row-pointer aliases, dynamic length pairings (`<name>` <-> `<name>_len`), and pointer/array dimensions.
3. **Code Generation**: Emits:
   - target-width compile-time `_Static_assert(sizeof(long) == 4 || sizeof(long) == 8, ...)` and compile-time width selection for `long` / `unsigned long`;
   - `static const j2s_obj _j2s_gen_objs[]` computed at compile time via standard `offsetof(parent_t, field)` and `sizeof(...)` expressions;
   - `static const j2s_struct _j2s_gen_structs[]` including `sizeof(struct_t)`;
   - `static const j2s_enum _j2s_gen_enums[]`, `static const j2s_enum_value _j2s_gen_enum_values[]`, and `static const char *const _j2s_gen_descs[]`;
   - `static const j2s_schema_t _j2s_gen_schema`;
   - `static inline const j2s_schema_t *J2S_SCHEMA_FN(void)` (defaults to `j2s_generated_schema`, customizable per translation unit);
   - `static inline void _j2s_init(j2s_ctx *ctx)` + a weak `_j2s_default_schema()` provider returning the generated schema (emitted under a runtime `#ifndef J2S_NO_DEFAULT_SCHEMA` guard, so defining that macro suppresses it; custom `J2S_SCHEMA_FN` naming plus per-unit `J2S_SCHEMA_API` exports let multiple schemas coexist in one binary without linker collisions).

## 2. Descriptor Schema & Legacy-Field Comparison

### 2.1 `j2s_obj`, `j2s_struct`, and `j2s_ctx` Layout Comparison

| Structure / Field | Legacy j2s | 1.0 (`include/j2s_types.h`) | Semantics & Migration Notes |
| :--- | :--- | :--- | :--- |
| `j2s_obj` alignment | `__attribute__((packed))` | Natural 4-byte alignment (`_pad0`) | Avoids unaligned loads; tables are `static const` in `.rodata` |
| `j2s_obj.name` | `char name[J2S_MAX_NAME]` | `const char *name` | NUL-terminated C member name string literal (max length `< J2S_MAX_NAME`, i.e., `< 64` bytes; cuts `.rodata` by 56-76% alongside `j2s_struct`/`j2s_enum`/`j2s_enum_value`) |
| `j2s_obj.type` | `uint8_t` (`j2s_type`) | `uint8_t` (`j2s_type`, `1..13`) | `INT_8..UINT_64`, `FLOAT`, `DOUBLE`, `STRING`, `STRUCT`, `BOOL` (enums use `INT_32` + `enum_index >= 0`) |
| `j2s_obj.flags` | `uint8_t` (`j2s_flag`) | `uint8_t` (`j2s_flag`) | Bitmask of `ARRAY`, `POINTER`, `DEP_ARRAY`, `DEP_POINTER`, `ARRAY_POINTER` |
| `j2s_obj.offset` | `uint32_t` | `uint32_t` | Byte offset inside parent struct (`offsetof`) |
| `j2s_obj.elem_size` | `uint32_t` | `uint32_t` | Outer element stride (`sizeof(row)` for 2D/row-pointer; `sizeof(elem)` for 1D/scalar) |
| `j2s_obj.num_elem` | `uint16_t` | `uint32_t` | Fixed outer element count (`1` for scalars/pointers; `N` for `T arr[N]`) |
| `j2s_obj.base_elem_size` | `uint32_t` | `uint32_t` | Inner element size for `DEP_ARRAY`, `DEP_POINTER`, and `ARRAY_POINTER` |
| `j2s_obj.next_index` | `int` | `int32_t` | Next sibling field in `objs[]` (`-1` terminates struct chain) |
| `j2s_obj.struct_index` | `int` | `int32_t` | Target `structs[]` index when `type == J2S_TYPE_STRUCT`, else `-1` |
| `j2s_obj.enum_index` | `int` | `int32_t` | Target `enums[]` index when member is an enum (`type == J2S_TYPE_INT_32`), else `-1` |
| `j2s_obj.len_index` | `int` | `int32_t` | Sibling `<name>_len` `objs[]` index for dynamic pointer arrays, else `-1` |
| `j2s_struct.name` | `char name[J2S_MAX_NAME]` | `const char *name` | NUL-terminated struct name string literal (max length `< J2S_MAX_NAME`) |
| `j2s_struct.struct_size` | *(not present)* | `uint32_t` | `sizeof(T)` metadata emitted by the 1.0 parser (validated against `unpadded_size <= struct_size` and preferred for transactional rollback backups; `j2s_struct_size()` continues to return the unpadded span -- see Section 4.5) |
| `j2s_enum.name` / `j2s_enum_value.name` | `char name[J2S_MAX_NAME]` | `const char *name` | NUL-terminated enum / enumerator name string literal (max length `< J2S_MAX_NAME`) |
| `j2s_ctx` table ptrs | Non-`const` pointers | `const` pointers | Compile-time enforcement that runtime never mutates schema tables |
| `j2s_ctx.num_desc` / `descs` | `int` / `const char **` | `int` / `const char *const *` | Preserved for `tools/dump.c` and `@<member>` template comments |

### 2.2 Entry Schema Validation (`j2s_validate_schema`)

During `j2s_ctx_init` (and `j2s_init`), `j2s_validate_schema` verifies:
1. Non-negative table counts, valid table pointers, and `0 <= root_index < num_struct` (note: `j2s_validate_schema` does **not** compare `schema->magic` against a fixed constant; `magic` is a per-schema hash used for cache identification).
2. Non-NULL, non-empty names strictly shorter than `J2S_MAX_NAME` (`64`), with **no duplicate struct names** and **no duplicate field names** within any struct.
3. Valid `type` (`J2S_TYPE_INT_8..J2S_TYPE_BOOL`), exact scalar `base_elem_size`/`elem_size` matching target C ABI widths, `elem_size > 0`, `base_elem_size > 0`, `(elem_size % base_elem_size) == 0`, `unpadded_size <= struct_size` when `struct_size != 0`, overflow-safe `uint64_t` offset/size arithmetic (no `uint32_t` wraparound), overflow-safe enum slice bounds (`en->num_value <= sc->num_enum_value - en->value_index`), and legal `flags` combinations (e.g., `ARRAY_POINTER` must appear with `ARRAY | POINTER`; `DEP_ARRAY` requires `ARRAY`; `DEP_POINTER` requires `POINTER` and `type == J2S_TYPE_STRING`; `J2S_TYPE_STRING` requires at least one array/pointer flag).
4. Valid `struct_index` (required when `type == J2S_TYPE_STRUCT`, rejected when non-empty on non-struct members), `enum_index` (when `>= 0`, requires `type == J2S_TYPE_INT_32` and `< num_enum`), `next_index`, and `len_index` (required on dynamic pointer arrays to reference a unique integer scalar sibling in the **same struct** with `flags == 0`, and required to be `-1` on all other members).
5. **Acyclic Struct Graph**: 3-color DFS detects both closed sibling-chain loops in `next_index` and direct or mutual struct recursion cycles across `J2S_TYPE_STRUCT` edges, returning `J2S_ERR_SCHEMA` on any violation.

## 3. Immutable View-Peeling Truth Table (`j2s_view_t`)

Instead of mutating `ctx->objs[i]` in place during array/pointer recursion (a legacy in-place mutation bug), `src/j2s.c` constructs a stack-local `j2s_view_t` from `ctx->objs[i]` and transforms it via two pure functions:
- `view_peel_array(v)`: If `DEP_ARRAY` is set, clears `DEP_ARRAY`, sets `num_elem = elem_size / base_elem_size`, and `elem_size = base_elem_size`. Otherwise clears `ARRAY`, sets `num_elem = 1`, and `elem_size = base_elem_size`.
- `view_peel_dynamic(v, len)`: Sets `offset = 0`, `len_index = -1`, `num_elem = len`. If `DEP_POINTER` is set, clears `DEP_POINTER`; else clears `ARRAY_POINTER | POINTER`. Finally, if `ARRAY` is already set, adds `DEP_ARRAY`; otherwise sets `ARRAY`.

The table below exhaustively covers every `(flags, type)` combination emitted by `tools/parser.c`:

| `flags` Combination | C Declaration Form (`type`) | JSON Shape | `dump` / `template` View Transition | `apply` (`modify`) & Transactional Ownership | `query` & `cache` Semantics |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `0` | Scalar / `enum` (`INT_*`, `UINT_*`, `FLOAT`, `DOUBLE`) | Number / Bool / Enum string | Terminal leaf at `base + offset` (`template`: zero / first enum name) | Parse scalar or enum name -> write at `base + offset` | `query`: overwrite leaf DOM node; `cache`: stored in `root_image` |
| `0` | Nested `struct S m` (`STRUCT`) | `{ ... }` | Recurse `dump_struct_stream(struct_index, base + offset, depth + 1)` | Recurse into `base + offset` (`depth + 1`) | `query`: project requested sub-keys; `cache`: scalars in `root_image`, inner pointers emitted in DFS order |
| `ARRAY` | `char s[N]` (`STRING`, simple string) | `"..."` | Leaf string: `strnlen(base + offset, N)` (`template`: `""`) | Copy up to `min(len, N - 1)` bytes + mandatory `'\0'` at `[copy_len]` | `query`: set string node; `cache`: stored inline in `root_image` |
| `ARRAY` | `T a[N]` (`SCALAR`, `ENUM`, or `STRUCT`) | `[e_0, ..., e_{N-1}]` | `J2S_IS_ARRAY`: peel via `view_peel_array(v)` -> `flags=0, num_elem=1, elem_size=base_elem_size`; step `offset + i * v.elem_size` | Iterate `i < min(JSON_len, N)` (or `@<name>_index` in `[0, N)`); recurse on peeled view | `query`: full array or `@<name>_index` subset; `cache`: inline in `root_image` (plus DFS records if `T` is `STRUCT` with pointers) |
| `POINTER` | `char *s` (`STRING`, simple string) | `"..."` | Leaf pointer string: `*(char **)(base + offset)` (`NULL` -> `""`; JSON roundtrip maps `NULL` to allocated `""`) | Allocate `len + 1` via `j2s_txn_alloc`, copy + `'\0'`, retire old `*(char **)` on commit | `query`: set string node; `cache`: 1 record (`is_null=1, byte_len=0` if `NULL`; else `is_null=0, byte_len=strlen(s)+1` so `""` has `byte_len=1`, preserving `NULL` vs `""` fidelity) |
| `POINTER` | `T *p` + `int p_len` (`SCALAR`, `ENUM`, `STRUCT`) | `[e_0, ..., e_{L-1}]` | Read `L = <name>_len` (`template`: `L=1`); deref `target = *(void **)(base+offset)`; peel via `view_peel_dynamic(v, L)` -> `flags=ARRAY, offset=0, num_elem=L` | If `@<name>_index` present: update existing `target` in `0..L-1` (with undo log). Else allocate `M * elem_size` via `j2s_txn_alloc`, populate `0..M-1`, write `<name>_len = M`, retire old buffer & inner struct pointers | `query`: project array / indexed elements; `cache`: 1 record of `L * elem_size` bytes (`is_null=1` if `target==NULL || L<=0`), followed by inner `STRUCT` pointer records |
| `ARRAY \| DEP_ARRAY` | `char s[N][K]` (`STRING`) or `T a[N][K]` (`SCALAR`/`ENUM`/`STRUCT`) | `["...", ...]` or `[[...], ...]` | Outer `view_peel_array(v)` -> `flags=ARRAY, num_elem=K, elem_size=base_elem_size` (`STRING` inner becomes simple `char[K]`; others peel a second time to `flags=0`) | Outer loop `0..N-1` at stride `K * sizeof(elem)`, inner string copy (`K-1` + NUL) or inner loop `0..K-1` | `query`: nested array / indexed projection; `cache`: inline in `root_image` |
| `POINTER \| DEP_POINTER` | `char **strs` + `int strs_len` (`STRING`) | `["s0", ..., "s_{L-1}"]` | Deref outer `char **target`; `view_peel_dynamic(v, L)` -> `flags=ARRAY\|POINTER, num_elem=L, elem_size=sizeof(char *)`; each slot peels to `POINTER` (`char *`) | Allocate outer `M * sizeof(char *)` + each inner string via `j2s_txn_alloc`; retire old inner `char *[0..old_L-1]` and old outer `char **` atomically on commit | `query`: array of strings; `cache`: 1 outer record (`is_null` or `L` slot markers) + `L` inner `POINTER` string records in index order |
| `ARRAY \| POINTER` | `char *s[N]` (`STRING`) or `T *a[N]` | `["s0", ..., "s_{N-1}"]` | `J2S_IS_ARRAY` (`ARRAY` without `ARRAY_POINTER`): `view_peel_array(v)` -> `flags=POINTER, num_elem=1, elem_size=sizeof(void *)`; each slot `i` is a dynamic `char *` at `offset + i * sizeof(void *)` | Fixed outer array of `N` pointers: for each `i < min(M, N)`, transactionally replace slot `i`'s `char *` and retire previous slot pointer | `query`: array of `N` strings; `cache`: outer slots zeroed in `root_image`, `N` per-slot `POINTER` records emitted in index order |
| `ARRAY \| POINTER \| ARRAY_POINTER` | `T (*ap)[K]` + `int ap_len` (`SCALAR`, `STRING`, or `STRUCT`) | `[[row0], ..., [row_{L-1}]]` (or `["row0", ...]` when `T=char`) | `J2S_IS_POINTER` (`ARRAY_POINTER` clears `J2S_IS_ARRAY`): read `L = <name>_len`, deref contiguous block `target`, `view_peel_dynamic(v, L)` -> `flags=ARRAY\|DEP_ARRAY, num_elem=L, elem_size=K*base_elem_size, base_elem_size=sizeof(T)` | Single contiguous allocation of `M * (K * sizeof(T))` bytes via `j2s_txn_alloc` (NOT an array of pointers!), write `<name>_len = M`, populate `M` rows of `K` elements, retire old block | `query`: 2D array (or 1D array of `char[K]` strings); `cache`: 1 contiguous record of `L * K * sizeof(T)` bytes (+ inner `STRUCT` pointer records if `T` is `STRUCT`) |

### Unsupported C Declarations Rejected by `tools/parser.c`
- `ARRAY | DEP_POINTER` (e.g., `char **arr[N]`): rejected at parse time.
- `POINTER | DEP_POINTER` on non-`char` types (e.g., `struct foo **ptrs` or `int **ptrs`): rejected (`dep pointer only for string`).
- Function pointers, flexible array members (`T arr[]` without size), and variable-length arrays.

## 4. JSON Mapping Rules

1. **Numbers**:
   - Integer tokens without `.` or `e`/`E` parse directly into `int64_t` (`[-2^63, 2^63-1]`) or `uint64_t` (`[2^63, 2^64-1]`) with zero intermediate `double` conversion.
   - Floating-point tokens (and integers overflowing `uint64_t`) parse via C-locale `strtod_l` (or clean-room decimal mantissa/exponent fallback), completely immune to comma-decimal `LC_NUMERIC` locales.
   - Printing uses `J2S_FLOAT_LEGACY` (`%1.6g`, matching legacy output byte-for-byte) by default, or `J2S_FLOAT_SHORTEST` (clean-room Schubfach shortest exact round-trip representation for IEEE-754 binary32/binary64), normalizing any locale radix character to `'.'`.
2. **Enums**:
   - Serialized as symbolic enum constant strings (`"MODE_MANUAL"`).
   - Unknown numeric values during `dump` log `WARN` and emit `"INVALID"`; unknown string names during `apply` log `WARN` and store `-1` (or return `J2S_ERR_RANGE` when `ctx->strict_mode == true`).
3. **Indexed Arrays (`@<name>_index`)**:
   - Sibling JSON key `"@<name>_index": [i0, i1, ...]` paired with `"<name>": [v0, v1, ...]` (or scalar shorthand when single index) targets specific indices during `apply` or `query`.
   - Negative indices (`< 0`) and indices `>= bound` log `WARN` and are safely skipped without pointer arithmetic underflow (or return `J2S_ERR_RANGE` in `strict_mode`).
4. **Duplicate Object Keys**:
   - Follows RFC 8259 interoperable last-key-wins semantics: when an input JSON object repeats a member key, the final occurrence takes effect.
5. **Unpadded Struct Size (`j2s_struct_size`)**:
   - `j2s_struct_size()` and `j2s_compute_struct_size_raw()` always compute the unpadded span `max(member.offset + member_total_bytes)` across all members of the struct (excluding compiler trailing padding) so binary `root_image` sizes and legacy callers remain 100% consistent. The `j2s_struct.struct_size` field stores the full `sizeof(T)` emitted by `j2s-parser` as metadata and is not returned by `j2s_struct_size()`.

## 5. Binary Struct Cache Format (`JS2F` / `J2S2`)

> **Compatibility Notice**: This release replaces the legacy unversioned raw binary cache with a self-describing, bounds-checked wire format. Legacy cache files are rejected cleanly with `J2S_ERR_CACHE`.

### 5.1 Wire Grammar

File-based caches (`j2s_cache_save` / `j2s_cache_load` / `j2s_save_struct_cache` / `j2s_load_struct_cache`) wrap a stream payload inside a 16-byte `JS2F` file envelope:

```text
+-------------------------------------------------------------------+
| File Envelope Header: j2s_cache_file_hdr_t (16 bytes, host-endian)|
|   uint32_t env_magic = 0x4632534A ("JS2F")                        |
|   uint32_t version   = 2                                          |
|   uint32_t auth_size (0 .. 4096; MUST equal caller auth_len)      |
|   uint32_t reserved  = 0                                          |
+-------------------------------------------------------------------+
| uint8_t auth_data[auth_size]                                      |
+-------------------------------------------------------------------+
| Stream Header: j2s_cache_stream_hdr_t (host-endian)                 |
|   uint32_t magic               = 0x3253324A ("J2S2")              |
|   uint32_t version             = 3                                |
|   uint32_t schema_magic        (== ctx->magic)                    |
|   uint8_t  endian              (1=little, 2=big)                  |
|   uint8_t  ptr_size            (== sizeof(void *))                |
|   uint16_t reserved            = 0                                |
|   char     struct_name[64]     (exact strcmp match required)      |
|   uint32_t root_size           (== j2s_struct_size(ctx, sidx))    |
|   uint32_t record_count        (0 .. 65536)                       |
|   uint64_t total_payload_bytes (0 .. 67108864 [64 MiB])           |
+-------------------------------------------------------------------+
| uint8_t root_image[root_size]                                     |
|   Raw scalar/fixed-array bytes of root struct with ALL pointer    |
|   slots sanitized to 0 before writing and zeroed again on load.   |
+-------------------------------------------------------------------+
| Pointer Records x record_count (deterministic schema DFS order):  |
|   j2s_cache_rec_hdr_t (76 bytes):                                 |
|     char     name[64]   (exact strcmp match against member name)  |
|     uint8_t  is_null    (1 = NULL pointer, 0 = allocated block)   |
|     uint8_t  flags      (must match descriptor flags)             |
|     uint16_t reserved   = 0                                       |
|     uint32_t elem_count (dynamic array length or 1 for char *)    |
|     uint32_t byte_len   (0 when is_null=1; strlen+1 for char *)   |
|   uint8_t payload[byte_len] (pointer slots sanitized to 0)        |
+-------------------------------------------------------------------+
```

Note that `NULL` `char *` writes `is_null = 1, byte_len = 0`, whereas an empty string `""` writes `is_null = 0, byte_len = 1, payload = {'\0'}`, preserving exact `NULL` vs `""` fidelity on binary cache roundtrip (unlike JSON roundtrip, which serializes `NULL` as `""` and deserializes `""` into a 1-byte allocated string).

The `schema_magic`, `endian`, and `ptr_size` fields prevent silent misinterpretation when two schemas share the same `struct_name` and `root_size` (e.g., reordered or retyped fields) or when a cache file is copied across architectures with different byte order or pointer width. For transparent file caching via `j2s_apply_file()` (`J2S_CACHE`), the cache `auth_data` hashes `(st_dev, st_ino, st_size, st_mtim, ctx->magic)` (excluding raw `struct stat` padding and volatile `st_atime`), and the derived cache filename includes a path hash so files with the same basename in different directories do not collide.

### 5.2 Crash-Safe File Atomicity & Transactional Rollback

- **Save (`j2s_cache_save`)**: Creates a mode-`0600` temporary sibling file in the target directory via `mkstemp`, writes the `JS2F` header + `auth_data` + `J2S2` stream via `j2s_write_all_fd` (retrying on `EINTR`, failing on short writes), calls `fsync(tmp_fd)`, `close(tmp_fd)`, atomically `rename(tmp_path, cache_path)`, and calls `fsync(dir_fd)` (unlinking `tmp_path` on any error; never truncating `cache_path` in place).
- **Load (`j2s_cache_load`)**: Opens `cache_path` once with `open(O_RDONLY | O_NOFOLLOW | O_CLOEXEC)`, runs `fstat(fd)` on that exact file descriptor to verify `S_ISREG(st_mode)`, `st_uid == getuid()`, and total file byte budget (`record_count`, `total_payload_bytes`, and `fstat` size must all agree), restores into an isolated staging buffer + `j2s_txn_t` transaction, and commits into `struct_ptr` (retiring any previously tracked pointers in `struct_ptr`) **only** after `consumed_records == record_count` and `consumed_bytes == total_payload_bytes`. Any error aborts `txn`, leaving `struct_ptr` and its existing tracked pointers completely untouched.
