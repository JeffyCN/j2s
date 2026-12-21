# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>

simple_examples = [
  {'name': '01_struct_to_json', 'defines': []},
  {'name': '02_json_to_struct', 'defines': []},
  {'name': '03_json_file_to_struct', 'defines': []},
  {'name': '04_query_json_from_struct', 'defines': []},
  {'name': '05_apply_json_to_struct', 'defines': []},
  {'name': '06_indexed_array', 'defines': []},
  {'name': '07_template_json', 'defines': ['J2S_ENABLE_DESC']},
  {'name': '08_enum', 'defines': []},
  {'name': '09_pointer', 'defines': []},
  {'name': '10_array_pointer', 'defines': []},
  {'name': '11_include', 'defines': []},
  {'name': '99_complicated', 'defines': []},
]

foreach ex : simple_examples
  name = ex['name']
  defines = ex['defines']
  ex_dir = meson.current_source_dir() / name
  gen_name = name + '_j2s_generated.h'

  gen_cmd = [
    py3, codegen_script, 'gen',
    '--parser', j2s_parser_native,
    '--input', '@INPUT@',
    '--include-name', 'input.h',
    '--out', '@OUTPUT@',
    '--depfile', '@DEPFILE@',
    '--depfile-target', '@OUTPUT@',
    '--incdir', ex_dir,
  ]
  ex_c_args = ['-DJ2S_GEN_HDR="' + gen_name + '"']
  foreach d : defines
    gen_cmd += ['--define', d]
    ex_c_args += ['-D' + d]
  endforeach
  gen_cmd += ['--', cc_pp_cmd]

  gen_hdr = custom_target('gen_example_' + name,
    input: files(name / 'input.h'),
    output: gen_name,
    depfile: gen_name + '.d',
    command: gen_cmd,
  )

  exe = executable('example_' + name,
    files(name / 'main.c'),
    schema_stub,
    gen_hdr,
    include_directories: [public_inc, internal_inc, include_directories(name)],
    c_args: ex_c_args,
    dependencies: [j2s_dep, m_dep],
    build_by_default: true,
  )

  input_json = ex_dir / 'input.json'
  ex_args = fs.exists(input_json) ? [input_json] : []
  test('example_' + name, exe,
    args: ex_args,
    suite: 'examples',
    timeout: 60,
  )
endforeach

m4_opt = get_option('m4_examples')
if not m4_opt.disabled()
  if m4_opt.enabled() and not meson.can_run_host_binaries()
    error('m4_examples=enabled requires meson.can_run_host_binaries() (or an exe_wrapper) for template examples 13 and 14')
  endif
  m4_prog = find_program('m4', required: m4_opt)
  bc_prog = find_program('bc', required: m4_opt)
  if m4_prog.found()
    m4_examples_enabled = true
    subdir('12_structs_to_json')
    if meson.can_run_host_binaries()
      subdir('13_m4_desc')
      if bc_prog.found()
        subdir('14_m4_sh_desc')
      endif
    endif
  endif
endif
