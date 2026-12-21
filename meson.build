# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>

project('j2s', 'c',
  version: '1.0.0',
  license: 'MIT',
  meson_version: '>=0.60.0',
  default_options: [
    'c_std=gnu11',
    'warning_level=2',
    'buildtype=debugoptimized',
    'default_library=static',
  ],
)

cc = meson.get_compiler('c')
fs = import('fs')
pkg = import('pkgconfig')

is_subproj = meson.is_subproject()
install_dev = not is_subproj
install_lib = install_dev or (get_option('default_library') != 'static')

threads_dep = dependency('threads')

public_inc = include_directories('include')
internal_inc = include_directories('internal')

public_headers = files(
  'include/j2s.h',
  'include/j2s_types.h',
  'include/j2s_json.h',
  'include/j2s_compat.h',
)

j2s_lib_sources = files(
  'src/j2s_json.c',
  'src/j2s.c',
  'src/j2s_utils.c',
)

j2s_lib_link_args = []
j2s_lib_link_depends = []
weak_syms_path = meson.current_source_dir() / 'src' / 'j2s_weak.syms'
if cc.has_link_argument('-Wl,--dynamic-list=' + weak_syms_path)
  j2s_lib_link_args += ['-Wl,--dynamic-list=' + weak_syms_path]
  j2s_lib_link_depends += files('src/j2s_weak.syms')
endif

if is_subproj and get_option('default_library') == 'both'
  j2s_lib = shared_library('j2s',
    j2s_lib_sources,
    include_directories: [public_inc, internal_inc],
    c_args: ['-DJ2S_LIB_ONLY=1'],
    link_args: j2s_lib_link_args,
    link_depends: j2s_lib_link_depends,
    override_options: ['c_std=gnu11'],
    dependencies: [threads_dep],
    version: meson.project_version(),
    soversion: '1',
    install: true,
  )
else
  j2s_lib = library('j2s',
    j2s_lib_sources,
    include_directories: [public_inc, internal_inc],
    c_args: ['-DJ2S_LIB_ONLY=1'],
    link_args: j2s_lib_link_args,
    link_depends: j2s_lib_link_depends,
    override_options: ['c_std=gnu11'],
    dependencies: [threads_dep],
    version: meson.project_version(),
    soversion: '1',
    install: install_lib,
  )
endif

if install_dev
  install_headers(public_headers, subdir: 'j2s')
  pkg.generate(j2s_lib,
    name: 'j2s',
    description: 'Schema-driven C struct <-> JSON converter library',
    subdirs: 'j2s',
    version: meson.project_version(),
  )
endif

j2s_dep = declare_dependency(
  include_directories: public_inc,
  link_with: j2s_lib,
  dependencies: [threads_dep],
)
meson.override_dependency('j2s', j2s_dep)

j2s_parser = executable('j2s-parser',
  'tools/parser.c',
  include_directories: [public_inc, internal_inc],
  c_args: ['-D_GNU_SOURCE'],
  override_options: ['c_std=gnu11'],
  install: install_dev,
)

if meson.is_cross_build()
  j2s_parser_native = executable('j2s-parser-native',
    'tools/parser.c',
    include_directories: [public_inc, internal_inc],
    c_args: ['-D_GNU_SOURCE'],
    override_options: ['c_std=gnu11'],
    native: true,
    install: false,
  )
else
  j2s_parser_native = j2s_parser
endif
meson.override_find_program('j2s-parser', j2s_parser_native)

tests_opt = get_option('tests')
examples_opt = get_option('examples')
bench_opt = get_option('bench')

build_tests = tests_opt.enabled() or (tests_opt.auto() and not is_subproj)
build_examples = examples_opt.enabled() or (examples_opt.auto() and not is_subproj)
build_bench = bench_opt.enabled() or (bench_opt.auto() and not is_subproj)

m4_examples_enabled = false

if build_tests or build_examples or build_bench
  py3 = import('python').find_installation('python3')
  m_dep = cc.find_library('m', required: false)

  cc_pp_cmd = cc.cmd_array()
  sys_root = meson.get_external_property('sys_root', '')
  if meson.is_cross_build() and sys_root != ''
    cc_pp_cmd += ['--sysroot=' + sys_root]
  endif
  cc_pp_cmd += get_option('c_args')

  codegen_script = files('scripts/j2s_codegen.py')
  schema_stub = files('scripts/j2s_schema_stub.c')
  dump_source = files('tools/dump.c')

  if build_tests
    subdir('tests')
  endif

  if build_examples
    subdir('examples')
  endif

  if build_bench
    subdir('bench')
  endif
endif

summary({
  'Library type': get_option('default_library'),
  'Unit tests': build_tests,
  'Examples': build_examples,
  'm4 examples': m4_examples_enabled,
  'Benchmark': build_bench,
}, bool_yn: true)
