project(
  'nix-store-tests',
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

nix_store = dependency('nix-store')

deps_private_maybe_subproject = [
  nix_store,
]
deps_public_maybe_subproject = []
subdir('nix-meson-build-support/subprojects')

subdir('nix-meson-build-support/export-all-symbols')
subdir('nix-meson-build-support/windows-version')

subdir('nix-meson-build-support/common')

fuzz_dependencies = deps_private + deps_private_no_pkgconfig

sources = files(
  'build-result.cc',
  'buildenv.cc',
  'common-protocol.cc',
  'content-address.cc',
  'daemon.cc',
  'derivation/advanced-attrs.cc',
  'derivation/external-formats.cc',
  'derivation/full-inputs.cc',
  'derivation/invariants.cc',
  'derivation/masked.cc',
  'derivation/path.cc',
  'derivation/resolution.cc',
  'derivation/write.cc',
  'derived-path.cc',
  'downstream-placeholder.cc',
  'dummy-store.cc',
  'filetransfer-request.cc',
  'filetransfer-retry.cc',
  'http-binary-cache-store.cc',
  'legacy-ssh-store.cc',
  'local-binary-cache-store.cc',
  'local-fs-store.cc',
  'local-overlay-store.cc',
  'local-store.cc',
  'machine-selection.cc',
  'machines.cc',
  'main.cc',
  'nar-info-disk-cache.cc',
  'nar-info.cc',
  'nix_api_store.cc',
  'outputs-query.cc',
  'outputs-spec.cc',
  'path-info.cc',
  'path.cc',
  'pathlocks.cc',
  'realisation.cc',
  'references.cc',
  's3-binary-cache-store.cc',
  's3-url.cc',
  'serve-protocol.cc',
  'ssh-store.cc',
  'store-open.cc',
  'store-reference.cc',
  'uds-remote-store.cc',
  'worker-protocol.cc',
  'worker-substitution.cc',
)

if host_machine.system() != 'windows'
  # Remote builds are not supported on Windows.
  sources += files('build-remote.cc', 'remote-machine-build.cc')
endif

include_dirs = [ include_directories('.') ]

if build_unit_tests
  rapidcheck = dependency('rapidcheck')
  unit_dependencies = fuzz_dependencies + [
    dependency('nix-store-c'),
    dependency('nix-store-test-support'),
    dependency('sqlite3', 'sqlite', version : '>=3.6.19'),
    rapidcheck,
    # See ../libutil-test-support/meson.build
    cxx.find_library(
      'rapidcheck',
      dirs : [ rapidcheck.get_variable('libdir') ],
      static : get_option('default_library') == 'static',
    ),
    dependency('gtest', main : true),
    dependency('gmock'),
    # `worker-protocol.cc` runs stackful coroutines; Boost is not in the
    # `nix-store` pkg-config file, so link Boost.Context here.
    dependency('boost', modules : [ 'context' ], include_type : 'system'),
  ]

  configdata = configuration_data()
  configdata.set_quoted('PACKAGE_VERSION', meson.project_version())
  configdata.set_quoted('NIX_STORE_DIR', nix_store.get_variable('storedir'))

  config_priv_h = configure_file(
    configuration : configdata,
    output : 'store-tests-config.hh',
  )

  this_exe = executable(
    meson.project_name(),
    sources,
    config_priv_h,
    dependencies : unit_dependencies,
    include_directories : include_dirs,
    link_args : linker_export_flags,
    # get main from gtest
    install : true,
    cpp_pch : do_pch ? [ 'pch/precompiled-headers.hh' ] : [],
  )

  test_env = {
    '_NIX_TEST_UNIT_DATA' : meson.current_source_dir() / 'data',
    'HOME' : meson.current_build_dir() / 'test-home',
    'NIX_STORE' : '',
  }

  if host_machine.system() != 'windows'
    test_env += {
      'NIX_REMOTE' : meson.current_build_dir() / 'test-home' / 'store',
    }
  endif

  test(
    meson.project_name(),
    this_exe,
    env : test_env,
    protocol : 'gtest',
  )

  # Build benchmarks if enabled
  if get_option('benchmarks')
    gbenchmark = dependency('benchmark', required : true)

    benchmark_sources = files(
      'bench-main.cc',
      'derivation/parser-bench.cc',
      'ref-scan-bench.cc',
      'register-valid-paths-bench.cc',
    )

    benchmark_exe = executable(
      'nix-store-benchmarks',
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
      'nix-store-benchmarks',
      benchmark_exe,
      env : {
        '_NIX_TEST_UNIT_DATA' : meson.current_source_dir() / 'data',
      },
    )
  endif
endif

if get_option('fuzzers')
  subdir('fuzz')
endif
