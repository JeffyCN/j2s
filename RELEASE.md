# j2s 1.0.0 Release Manifest

This file records the release metadata for the initial public release of
`j2s` 1.0.0 (single-initial-commit project).

## Git Release Plan

- Branch: `main`
- History: exactly ONE commit (the initial project commit)
- Tag: `v1.0.0` (annotated, tagged on the initial commit)

## GitHub Repository Metadata

- Repository: `JeffyCN/j2s`
- Description (160-char budget):

  Schema-driven C struct <-> JSON conversion library. Build-time header
  parser, self-contained JSON core, zero third-party dependencies. MIT.

- Topics: `c`, `json`, `serialization`, `struct`, `embedded`,
  `code-generation`, `mit-license`, `zero-dependencies`, `meson`

## Release Checklist

1. `meson setup build -Dwerror=true -Dm4_examples=enabled && meson compile -C build && meson test -C build` -- 30/30 suites PASS (GCC & Clang, static & shared).
2. ASan+UBSan (`-Db_sanitize=address,undefined`) & TSan (`-Db_sanitize=thread`) -- clean.
3. `bash tools/verify_gates.sh` -- Gates 0..4 PASS (ASCII/hygiene/MIT-only
   scan, 3 must-fail negative controls, README Quick Start compile+run via Meson).
4. `./build/bench/j2s_bench` / `meson test -C build --benchmark` -- canonical numbers recorded in README ("Benchmark").
5. Tag `v1.0.0`, push `main` (single commit) and `v1.0.0`, publish GitHub release (see CHANGELOG.md).
