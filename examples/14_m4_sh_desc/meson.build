# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>

ex14_input = custom_target('m4_14_m4_sh_desc',
  input: files('desc.m4', 'input.h.in'),
  output: '.input.h',
  depfile: 'm4_14_m4_sh_desc.d',
  command: [
    py3, codegen_script, 'm4',
    '--m4', m4_prog,
    '--src-dir', meson.current_source_dir(),
    '--extra-path', fs.parent(bc_prog.full_path()),
    '--out', '@OUTPUT@',
    '--depfile', '@DEPFILE@',
    '--depfile-target', '@OUTPUT@',
    '@INPUT@',
  ],
)

ex14_gen = custom_target('gen_14_m4_sh_desc',
  input: ex14_input,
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

ex14_dump = executable('dump_14_m4_sh_desc',
  dump_source,
  schema_stub,
  ex14_input,
  ex14_gen,
  include_directories: [public_inc, internal_inc],
  c_args: ['-DJ2S_ENABLE_DESC'],
  dependencies: [j2s_dep],
  build_by_default: false,
)

ex14_tpl_raw = custom_target('tpl_raw_14_m4_sh_desc',
  output: 'j2s_template.json',
  capture: true,
  command: [ex14_dump, '--template'],
)

ex14_tpl = custom_target('tpl_14_m4_sh_desc',
  input: ex14_tpl_raw,
  output: 'j2s_generated_template_json.h',
  command: [
    py3, codegen_script, 'template',
    '--input', '@INPUT@',
    '--out', '@OUTPUT@',
  ],
)

ex14_exe = executable('example_14_m4_sh_desc',
  files('main.c'),
  schema_stub,
  ex14_input,
  ex14_gen,
  ex14_tpl,
  include_directories: [public_inc, internal_inc],
  c_args: ['-DJ2S_ENABLE_DESC'],
  dependencies: [j2s_dep],
)

test('example_14_m4_sh_desc', ex14_exe,
  suite: 'examples',
  timeout: 60,
)
