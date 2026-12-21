# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>

bench_gen = custom_target('gen_bench',
  input: files('input.h'),
  output: 'j2s_generated.h',
  depfile: 'j2s_generated.h.d',
  command: [
    py3, codegen_script, 'gen',
    '--parser', j2s_parser_native,
    '--input', '@INPUT@',
    '--include-name', 'input.h',
    '--out', '@OUTPUT@',
    '--depfile', '@DEPFILE@',
    '--depfile-target', '@OUTPUT@',
    '--incdir', meson.current_source_dir(),
    '--', cc_pp_cmd,
  ],
)

bench_exe = executable('j2s_bench',
  files('main.c'),
  schema_stub,
  bench_gen,
  include_directories: [public_inc],
  dependencies: [j2s_dep, m_dep],
)

benchmark('j2s_bench', bench_exe,
  suite: 'bench',
  timeout: 120,
)
