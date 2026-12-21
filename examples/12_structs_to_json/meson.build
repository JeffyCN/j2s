# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>

ex12_input = custom_target('m4_12_structs_to_json',
  input: files('desc.m4', 'input.h.in'),
  output: '.input.h',
  depfile: 'm4_12_structs_to_json.d',
  command: [
    py3, codegen_script, 'm4',
    '--m4', m4_prog,
    '--src-dir', meson.current_source_dir(),
    '--out', '@OUTPUT@',
    '--depfile', '@DEPFILE@',
    '--depfile-target', '@OUTPUT@',
    '@INPUT@',
  ],
)

ex12_gen = custom_target('gen_12_structs_to_json',
  input: ex12_input,
  output: 'j2s_generated.h',
  depfile: 'j2s_generated.h.d',
  command: [
    py3, codegen_script, 'gen',
    '--parser', j2s_parser_native,
    '--input', '@INPUT@',
    '--include-name', '.input.h',
    '--out', '@OUTPUT@',
    '--depfile', '@DEPFILE@',
    '--depfile-target', '@OUTPUT@',
    '--incdir', meson.current_build_dir(),
    '--incdir', meson.current_source_dir(),
    '--define', 'ENABLE_DESC_STRUCT',
    '--', cc_pp_cmd,
  ],
)

ex12_exe = executable('example_12_structs_to_json',
  files('main.c'),
  schema_stub,
  ex12_input,
  ex12_gen,
  include_directories: [public_inc, internal_inc],
  c_args: ['-DENABLE_DESC_STRUCT'],
  dependencies: [j2s_dep],
)

test('example_12_structs_to_json', ex12_exe,
  suite: 'examples',
  timeout: 60,
)
