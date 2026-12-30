project(
  'nix-fetchers-tests',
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

deps_private_maybe_subproject = [
  dependency('nix-store-test-support'),
  dependency('nix-fetchers'),
  dependency('nix-fetchers-c'),
]
deps_public_maybe_subproject = []
subdir('nix-meson-build-support/subprojects')

subdir('nix-meson-build-support/export-all-symbols')
subdir('nix-meson-build-support/windows-version')

rapidcheck = dependency('rapidcheck')
deps_private += rapidcheck
# See ../libutil-test-support/meson.build
deps_private_no_pkgconfig += cxx.find_library(
  'rapidcheck',
  dirs : [ rapidcheck.get_variable('libdir') ],
  static : get_option('default_library') == 'static',
)

gtest = dependency('gtest', main : true)
deps_private += gtest

gmock = dependency('gmock')
deps_private += gmock

libgit2 = dependency('libgit2')
deps_private += libgit2

zlib = dependency('zlib')
deps_private += zlib

subdir('nix-meson-build-support/common')

sources = files(
  'access-tokens.cc',
  'attrs.cc',
  'git-lfs-fetch.cc',
  'git-utils.cc',
  'git.cc',
  'input.cc',
  'merkle-tar-adapter.cc',
  'nix_api_fetchers.cc',
  'path-fingerprint.cc',
  'public-key.cc',
  'registry.cc',
)

include_dirs = [ include_directories('.') ]


this_exe = executable(
  meson.project_name(),
  sources,
  dependencies : deps_private_subproject + deps_private + deps_private_no_pkgconfig,
  include_directories : include_dirs,
  link_args : linker_export_flags,
  # get main from gtest
  install : true,
)

test(
  meson.project_name(),
  this_exe,
  env : {
    '_NIX_TEST_UNIT_DATA' : meson.current_source_dir() / 'data',
    'HOME' : meson.current_build_dir() / 'test-home',
    'NIX_STORE' : '',
  },
  protocol : 'gtest',
)
