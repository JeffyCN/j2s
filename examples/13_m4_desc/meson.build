# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>

ex13_input = custom_target('m4_13_m4_desc',
  input: files('desc.m4', 'input.h.in'),
  output: '.input.h',
  depfile: 'm4_13_m4_desc.d',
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

ex13_gen = custom_target('gen_13_m4_desc',
  input: ex13_input,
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
    '--define', 'J2S_ENABLE_DESC',
    '--', cc_pp_cmd,
  ],
)

ex13_dump = executable('dump_13_m4_desc',
  dump_source,
  schema_stub,
  ex13_input,
  ex13_gen,
  include_directories: [public_inc, internal_inc],
  c_args: ['-DJ2S_ENABLE_DESC'],
  dependencies: [j2s_dep],
  build_by_default: false,
)

ex13_tpl_raw = custom_target('tpl_raw_13_m4_desc',
  output: 'j2s_template.json',
  capture: true,
  command: [ex13_dump, '--template'],
)

ex13_tpl = custom_target('tpl_13_m4_desc',
  input: ex13_tpl_raw,
  output: 'j2s_generated_template_json.h',
  command: [
    py3, codegen_script, 'template',
    '--input', '@INPUT@',
    '--out', '@OUTPUT@',
  ],
)

ex13_exe = executable('example_13_m4_desc',
  files('main.c'),
  ex13_tpl,
  include_directories: [public_inc],
  c_args: ['-DJ2S_ENABLE_DESC'],
)

test('example_13_m4_desc', ex13_exe,
  suite: 'examples',
  timeout: 60,
)
