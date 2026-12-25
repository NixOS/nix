project(
  'nix-util-tests',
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
build_unit_tests = get_option('unit-tests')

subdir('nix-meson-build-support/deps-lists')

deps_private_maybe_subproject = [
  dependency('nix-util'),
]
deps_public_maybe_subproject = []
subdir('nix-meson-build-support/subprojects')

subdir('nix-meson-build-support/export-all-symbols')
subdir('nix-meson-build-support/windows-version')

subdir('nix-meson-build-support/common')

fuzz_dependencies = deps_private + deps_private_no_pkgconfig

sources = files(
  'alignment.cc',
  'archive.cc',
  'args.cc',
  'signals.cc',
  'base-n.cc',
  'bump-memory-resource.cc',
  'canon-path-shared.cc',
  'canon-path.cc',
  'checked-arithmetic.cc',
  'chunked-vector.cc',
  'closure.cc',
  'compression.cc',
  'config.cc',
  'crypto/secret-key.cc',
  'current-process.cc',
  'environment-variables.cc',
  'error.cc',
  'executable-path.cc',
  'file-content-address.cc',
  'file-descriptor.cc',
  'file-system-at.cc',
  'file-system.cc',
  'filename-shared.cc',
  'filename.cc',
  'fmt.cc',
  'fs-sink.cc',
  'fun.cc',
  'git.cc',
  'hash.cc',
  'hilite.cc',
  'json-utils.cc',
  'logging.cc',
  'lru-cache.cc',
  'main.cc',
  'memo.cc',
  'memory-source-accessor.cc',
  'monitorfdhup.cc',
  'nar-listing.cc',
  'nix_api_util.cc',
  'nix_api_util_internal.cc',
  'os-canon-path.cc',
  'os-filename.cc',
  'pool.cc',
  'position.cc',
  'processes.cc',
  'ref.cc',
  'serialise.cc',
  'sort.cc',
  'source-accessor.cc',
  'spawn.cc',
  'strings.cc',
  'suggestions.cc',
  'tarfile.cc',
  'terminal.cc',
  'topo-sort.cc',
  'url.cc',
  'util.cc',
  'with-top.cc',
  'xml-writer.cc',
)

if host_machine.system() != 'windows'
  subdir('unix')
endif

if host_machine.system() == 'darwin'
  subdir('darwin')
endif

if host_machine.system() == 'linux'
  subdir('linux')
endif

include_dirs = [ include_directories('.') ]

if build_unit_tests
  rapidcheck = dependency('rapidcheck')
  unit_dependencies = fuzz_dependencies + [
    dependency('nix-util-c'),
    dependency('nix-util-test-support'),
    rapidcheck,
    # See ../libutil-test-support/meson.build
    cxx.find_library(
      'rapidcheck',
      dirs : [ rapidcheck.get_variable('libdir') ],
      static : get_option('default_library') == 'static',
    ),
    dependency('gtest', main : false),
    dependency('gmock'),
    dependency('libzstd', version : '>= 1.4.0'),
  ]

  configdata = configuration_data()
  configdata.set_quoted('PACKAGE_VERSION', meson.project_version())

  config_priv_h = configure_file(
    configuration : configdata,
    output : 'util-tests-config.hh',
  )

  this_exe = executable(
    meson.project_name(),
    sources,
    config_priv_h,
    dependencies : unit_dependencies,
    include_directories : include_dirs,
    link_args : linker_export_flags,
    install : true,
    cpp_pch : do_pch ? [ 'pch/precompiled-headers.hh' ] : [],
  )
endif

if get_option('fuzzers')
  subdir('fuzz')
endif

if build_unit_tests
  test(
    meson.project_name(),
    this_exe,
    env : {
      '_NIX_TEST_UNIT_DATA' : meson.current_source_dir() / 'data',
    },
    protocol : 'gtest',
  )

  # Run the same tests again under `enosys` to exercise fallback paths on Linux.
  if host_machine.system() == 'linux'
    enosys = find_program('enosys', required : false)
    if enosys.found()
      test(
        meson.project_name() + '-without-new-syscalls',
        enosys,
        args : [
          '--syscall', 'openat2',
          '--syscall', 'fchmodat2',
          '--syscall', 'close_range',
          '--syscall', 'copy_file_range',
          '--',
          this_exe,
        ],
        env : {
          '_NIX_TEST_UNIT_DATA' : meson.current_source_dir() / 'data',
        },
        protocol : 'gtest',
      )
    endif
  endif

  # Build benchmarks if enabled
  if get_option('benchmarks')
    gbenchmark = dependency('benchmark', required : true)

    benchmark_sources = files(
      'bench-main.cc',
      'reference-rewrite-bench.cc',
    )

    benchmark_exe = executable(
      'nix-util-benchmarks',
      benchmark_sources,
      config_priv_h,
      dependencies : unit_dependencies + [
        gbenchmark,
      ],
      include_directories : include_dirs,
      link_args : linker_export_flags,
      install : true,
      cpp_pch : do_pch ? [ 'pch/precompiled-headers.hh' ] : [],
    )

    benchmark(
      'nix-util-benchmarks',
      benchmark_exe,
      env : {
        '_NIX_TEST_UNIT_DATA' : meson.current_source_dir() / 'data',
      },
      timeout : 90,
    )
  endif
endif
