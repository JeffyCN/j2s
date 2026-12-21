# j2s - Schema-Driven C Struct <-> JSON Converter

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C Standard](https://img.shields.io/badge/C-C11-informational.svg)](meson.build)

`j2s` is a lightweight, zero-dependency C11 library and build-time header parser that converts arbitrary C structs to and from JSON using static descriptor tables generated directly from standard C header files.

Release 1.0.0 is a clean-room architectural rewrite that removes the bundled `cJSON` fork, eliminates runtime descriptor-table mutation, preserves full 64-bit integer precision, streams struct-to-JSON output directly without intermediate DOM allocations, and provides a coherent `const`-correct primary API, with an opt-in `j2s_compat.h` header for drop-in legacy-j2s source compatibility.

## Key Features

- **Zero Third-Party Dependencies**: Self-contained clean-room embedded JSON kernel (`j2s_json_*`) supporting RFC 8259 objects, arrays, strings (full escape + UTF-16 surrogate pair `\uXXXX` decoding to UTF-8), booleans, `null`, and 3-channel numbers (`int64_t`, `uint64_t`, `double`).
- **Build-Time Header Reflection (`j2s-parser`)**: Parses annotated C `struct` and `enum` headers into immutable `static const` descriptor tables (`j2s_generated.h`) using standard `offsetof` and `sizeof` expressions -- no runtime reflection DSL or manual boilerplate required.
- **Rich C Type Coverage**:
  - Scalars: `bool`, `int8_t`..`int64_t`, `uint8_t`..`uint64_t`, `float`, `double`, and `enum` (mapped to symbolic enum names in JSON).
  - Strings: fixed `char buf[N]` (guaranteed NUL-terminated on truncation) and dynamic `char *`.
  - Containers: nested structs, 1D/2D fixed arrays, dynamic pointer arrays paired with sibling `<name>_len` integer fields, `char **` string lists, and `T (*ptr)[K]` dynamic row-pointer arrays.
  - Partial updates, sparse `@<name>_index` indexed array patches/queries, sub-JSON query projections, `@<member>` template comments, `@enum` schema dumps, and hardened binary struct caching (`JS2F`/`J2S2`).
- **High Performance & Low Memory Footprint**:
  - Direct streaming serializer (`j2s_dump_to_buf` / `j2s_dump_ex`) with clean-room Schubfach shortest-roundtrip floats and SWAR ASCII escaping writes JSON straight into a contiguous buffer (including zero-heap caller-owned storage via `j2s_buf_init_fixed`) without building an intermediate DOM (single-alloc, `0` realloc on `bench_cfg`; `48.9 us` med / `34.4 us` min).
  - DOM-bypassing streaming `j2s_apply_str` parser (with seamless DOM fallback for `@<name>_index` sparse patches, duplicate keys, and syntax diagnostics; immediate located returns on strict type/range errors without DOM fallback), compact `const char *name` descriptors (`-57.7%` `.rodata`), and precomputed FNV-1a O(1) field/struct/enum hash tables cut `apply` peak heap by `94.8%` (`72.9 KB` -> `3.8 KB` on `bench_cfg`; `56.8 us` med / `46.8 us` min, `2.0 us` query med / `1.7 us` min).
- **Thread Safety & Transactional Memory Ownership**:
  - Descriptor tables are `const` and read-only; `const j2s_ctx *` operations (`dump`, `query`, `template_dump`, `cache_save`) are lock-free and never write to `ctx`.
  - Dynamic pointer replacement (`apply` and `cache_load`) is transactional: new nested allocations are built first and committed atomically, preserving the previous struct state on OOM or malformed input.

## Quick Start

### 1. Define Your C Header (`my_config.h`)

```c
#ifndef MY_CONFIG_H
#define MY_CONFIG_H

#include <stdint.h>
#include <stdbool.h>

typedef enum {
    MODE_AUTO = 0,
    MODE_MANUAL = 1,
} run_mode_t;

typedef struct {
    /* @desc: device identifier */
    char name[32];
    uint64_t serial_id;
    run_mode_t mode;
    double gain;
    int * thresholds;
    int thresholds_len;
} device_cfg_t;

#endif /* MY_CONFIG_H */
```

### 2. Generate `j2s_generated.h`

Preprocess the header (preserving comments for `@desc` annotations) and run `j2s-parser`:

```sh
meson setup build -Dtests=disabled -Dexamples=disabled -Dbench=disabled
meson compile -C build
grep -v '^[[:space:]]*#[[:space:]]*include[[:space:]]*<' my_config.h > .stripped.h
cc -E -C -P .stripped.h > .output.h
{ echo '#include "my_config.h"'; ./build/j2s-parser .output.h; } > j2s_generated.h
```

### 3. Serialize, Modify, and Query (primary API)

```c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "j2s.h"
#include "j2s_generated.h"

int main(void) {
    j2s_ctx ctx;
    j2s_parse_err_t perr;
    if (j2s_ctx_init(&ctx, j2s_generated_schema(), -1) != J2S_OK)
        return 1;

    device_cfg_t cfg = {0};
    const char *patch =
        "{\"name\":\"unit-a\",\"serial_id\":18446744073709551615,"
        "\"mode\":\"MODE_MANUAL\",\"gain\":2.5,"
        "\"thresholds\":[10,20,30]}";

    /* len == 0 means "NUL-terminated C string" (strlen applied internally) */
    if (j2s_apply_str(&ctx, patch, 0, &cfg, &perr) != J2S_OK) {
        fprintf(stderr, "apply failed at %u:%u: %s\n",
                perr.line, perr.col, perr.msg);
        j2s_ctx_deinit(&ctx);
        return 1;
    }

    j2s_dump_opts_t opts = { .pretty = true, .float_mode = J2S_FLOAT_SHORTEST };
    char *json = j2s_dump_ex(&ctx, NULL, &cfg, &opts, NULL);
    puts(json);
    j2s_free_str(json);

    j2s_ctx_deinit(&ctx); /* automatically frees managed cfg.thresholds */
    return 0;
}
```

Compile and link against `libj2s.a`:

```sh
cc -O2 -Iinclude app.c build/libj2s.a -pthread -o app
```

For multi-schema applications, include each generated header in exactly one translation unit and give it a unique accessor name: `#define J2S_SCHEMA_FN app_schema` before including. Add `#define J2S_SCHEMA_API` in that unit to export the accessor (declare `const j2s_schema_t *app_schema(void);` where used), and define `#define J2S_NO_DEFAULT_SCHEMA` in every unit except the one whose schema `j2s_init()` should auto-load.

## Building & Testing

`j2s` uses [Meson](https://mesonbuild.com/) (`>= 0.60.0`) and Ninja.

### Quick Build & Test

```sh
meson setup build -Dwerror=true
meson compile -C build
meson test -C build --print-errorlogs
```

### Common Workflows

| Command | Description |
| :--- | :--- |
| `meson setup build` | Configure default build (`libj2s.a`, `j2s-parser`, 15 unit tests, 15 examples, benchmark) |
| `meson compile -C build` | Compile library, parser, tests, examples, and benchmark |
| `meson test -C build` | Run all 30 regression suites (`unit` + `examples`) |
| `meson test -C build --suite unit` | Run all 15 unit test suites (`tests/01..15`) |
| `meson test -C build --suite examples` | Run all 15 example programs (`examples/01..99`) |
| `meson test -C build --benchmark --verbose` | Run the 500-iteration performance benchmark (`bench/`) |
| `meson install -C build --destdir /tmp/stage` | Install headers (`include/j2s/`), `libj2s`, `j2s-parser`, and `j2s.pc` |
| `bash tools/verify_gates.sh` | Run hygiene, must-fail negative controls, and README Quick Start gates |

### Build Options (`meson_options.txt`)

| Option | Default | Description |
| :--- | :--- | :--- |
| `-Ddefault_library=static\|shared\|both` | `static` | Library linkage (`libj2s.a`, `libj2s.so`, or both) |
| `-Dtests=auto\|enabled\|disabled` | `auto` | Build and register all 15 unit test suites (`enabled` standalone, `disabled` when subproject) |
| `-Dexamples=auto\|enabled\|disabled` | `auto` | Build and register example programs (`enabled` standalone, `disabled` when subproject) |
| `-Dm4_examples=auto\|enabled\|disabled` | `auto` | Build m4/shell template examples (requires `m4`, `bc`, and runnable host binaries) |
| `-Dbench=auto\|enabled\|disabled` | `auto` | Build and register the benchmark binary (`enabled` standalone, `disabled` when subproject) |

### Sanitizers (ASan+UBSan & TSan)

```sh
# AddressSanitizer + UndefinedBehaviorSanitizer (strict LeakSanitizer)
meson setup build-asan -Db_sanitize=address,undefined -Dwerror=true
meson compile -C build-asan
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
meson test -C build-asan --print-errorlogs

# ThreadSanitizer (8-thread shared-context verification)
meson setup build-tsan -Db_sanitize=thread -Dwerror=true -Dexamples=disabled -Dbench=disabled
setarch "$(uname -m)" -R meson compile -C build-tsan
TSAN_OPTIONS=halt_on_error=1 \
setarch "$(uname -m)" -R meson test -C build-tsan --suite unit --print-errorlogs
```

### Consuming via `pkg-config` or Meson Subproject

After `meson install`, downstream builds can query `pkg-config --cflags --libs j2s`. When embedded as a Meson subproject, `dependency('j2s')` and `find_program('j2s-parser')` resolve automatically without building `j2s` internal tests/examples or installing `j2s` dev artifacts. Link-time weak overrides (`_j2s_default_schema`, `j2s_alloc_data`, `j2s_release_data`) rely on static linkage or ELF dynamic interposition (guarded via `--dynamic-list`); `j2s_ctx_init(&ctx, schema, -1)` and `j2s_set_alloc_hooks()` work portably across all platforms and shared library formats.

## Benchmark (legacy j2s vs 1.0)

Measured on the verification host (`x86_64 Linux`, `gcc 12.2`, `bench_cfg`, `500` iterations via `./build/bench/j2s_bench` with `-Dbuildtype=release`, 5-run medians):

| Metric | Legacy j2s (`cJSON` fork) | 1.0.0 (Meson release, 5-run med / min) | Improvement |
| :--- | ---: | ---: | :--- |
| `dump_us_per_op` | `397.6 us` | `48.9 us` (min `34.4 us`) | **8.1x - 11.6x faster** (1 alloc, 0 realloc) |
| `modify_us_per_op` | `298.6 us` | `56.8 us` (min `46.8 us`) | **5.3x - 6.4x faster** |
| `query_us_per_op` | `7.7 us` | `2.0 us` (min `1.7 us`) | **3.9x - 4.5x faster** |
| `json_size` | `3646 B` (lossy `int64`) | `3673 B` (lossless `int64` + `bool`) | Exact 64-bit ints & native booleans |
| `peak_rss_kb` | `1124 KB` | `1064 KB` | **-5.3%** (`apply` peak heap **3.8 KB**, -94.8%) |

## Repository Layout & Examples

- `include/j2s.h`, `include/j2s_types.h`, `include/j2s_json.h`: public headers (primary API + descriptor types + JSON kernel).
- `include/j2s_compat.h`: opt-in legacy-j2s source-compatibility layer (not included by `j2s.h`).
- `internal/common.h`: repo-internal helper macros for library/tests/tools (isolated outside `include/`, never installed or exposed to subproject consumers).
- `src/j2s_json.c`, `src/j2s.c`, `src/j2s_utils.c`: Embedded JSON kernel, conversion engine, runtime hash indices, transactional allocator tracker, and atomic cache I/O.
- `tools/parser.c`, `tools/dump.c`: Header reflection generator (`j2s-parser`) and build-time schema/template inspector source (`tools/dump.c`, compiled alongside an application's `j2s_generated.h`).
- `tests/01..07` & `examples/01..99`: Baseline behavioral specification covering scalars, strings, arrays, dynamic pointers, row pointers, enums, unions, and macros (using the primary API).
- `tests/13_compat`: legacy-j2s compatibility regression suite exercising `j2s_compat.h` end-to-end.
- `tests/08..12`, `tests/14_regressions` & `tests/15_weak_hooks`: advanced regression suites covering RFC 8259 JSON escapes/UTF-8/errors, 64-bit integer & locale-safe float precision, bounds/depth/OOM/alias safety, hardened binary cache corruption/TOCTOU defense, 8-thread concurrent operations, permanent P0/P1/streaming/type/range/API regressions, and standalone weak allocator override linkage.

## Limitations

- `j2s-parser` targets C `typedef struct` and `typedef enum` definitions (along with file-scope `typedef` scalar, array, and row-pointer aliases); bare non-`typedef` `struct`/`enum` declarations, pointer-to-pointer struct arrays (`struct T **`), `ARRAY|DEP_POINTER`, function pointers, and bitfield members (named or anonymous) are rejected.
- Binary struct caches (`JS2F`/`J2S2`) capture host-endian scalar layouts and are valid only on the same ABI/architecture and matching schema definition.

## Documentation

- [Protocol, Descriptor Tables & Binary Cache Specification](docs/protocol.md)
- [Public API Reference (Primary API + JSON Kernel + Concurrency Contracts)](docs/api.md)
- [Migration Guide: legacy j2s to 1.0.0](docs/migration-from-legacy-j2s.md)
- [Changelog](CHANGELOG.md)

## License

`j2s` is distributed under the terms of the [MIT License](LICENSE).
