project(
  'nix-store-test-support',
  'cpp',
  version : files('.version'),
  default_options : [
    'cpp_std=c++23',
    # TODO(Qyriad): increase the warning level
    'warning_level=1',
    'errorlogs=true', # Please print logs for tests that fail
  ],
  meson_version : '>= 1.8',
  license : 'LGPL-2.1-or-later',
)

cxx = meson.get_compiler('cpp')

subdir('nix-meson-build-support/deps-lists')

deps_private_maybe_subproject = []
deps_public_maybe_subproject = [
  dependency('nix-util'),
  dependency('nix-util-test-support'),
  dependency('nix-store'),
  dependency('nix-store-c'),
]
subdir('nix-meson-build-support/subprojects')

rapidcheck = dependency('rapidcheck')
deps_public += rapidcheck
# See ../libutil-test-support/meson.build
deps_private_no_pkgconfig += cxx.find_library(
  'rapidcheck',
  dirs : [ rapidcheck.get_variable('libdir') ],
  static : get_option('default_library') == 'static',
)

gtest = dependency('gtest')
deps_public += gtest

subdir('nix-meson-build-support/common')

sources = files(
  'derived-path.cc',
  'https-store.cc',
  'libstore-network.cc',
  'named-key.cc',
  'outputs-spec.cc',
  'path.cc',
  'test-main.cc',
)

subdir('include/nix/store/tests')

subdir('nix-meson-build-support/export-all-symbols')
subdir('nix-meson-build-support/windows-version')

this_library = library(
  'nix-store-test-support',
  sources,
  soversion : nix_soversion,
  dependencies : deps_public + deps_private + deps_public_no_pkgconfig + deps_private_no_pkgconfig,
  include_directories : include_dirs,
  link_args : linker_export_flags,
  prelink : true, # For C++ static initializers
  install : true,
)

install_headers(headers, subdir : 'nix/store/tests', preserve_path : true)

libraries_private = []

subdir('nix-meson-build-support/export')
