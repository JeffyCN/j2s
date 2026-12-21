# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>

test_suites = [
  '01_basic',
  '02_array',
  '03_pointer',
  '04_array_ptr',
  '05_index_array',
  '06_enum',
  '07_string',
  '08_json_kernel',
  '09_int64_float',
  '10_safety_bounds',
  '11_cache_robustness',
  '12_api_threads',
  '13_compat',
  '14_regressions',
  '15_weak_hooks',
]

foreach suite : test_suites
  suite_dir = meson.current_source_dir() / suite
  gen_name = suite + '_j2s_generated.h'

  gen_hdr = custom_target('gen_test_' + suite,
    input: files(suite / 'input.h'),
    output: gen_name,
    depfile: gen_name + '.d',
    command: [
      py3, codegen_script, 'gen',
      '--parser', j2s_parser_native,
      '--input', '@INPUT@',
      '--include-name', 'input.h',
      '--out', '@OUTPUT@',
      '--depfile', '@DEPFILE@',
      '--depfile-target', '@OUTPUT@',
      '--incdir', suite_dir,
      '--', cc_pp_cmd,
    ],
  )

  exe = executable('test_' + suite,
    files(suite / 'main.c'),
    schema_stub,
    gen_hdr,
    include_directories: [public_inc, internal_inc, include_directories(suite)],
    c_args: ['-DJ2S_GEN_HDR="' + gen_name + '"'],
    dependencies: [j2s_dep, m_dep],
    build_by_default: true,
  )

  input_json = suite_dir / 'input.json'
  test_args = fs.exists(input_json) ? [input_json] : []
  test(suite, exe,
    args: test_args,
    suite: 'unit',
    timeout: 60,
  )
endforeach
