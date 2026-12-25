# This is just a top-level project to include all the others as subprojects
# for development shell purposes (when building via Nix) or for distro packaging purposes.

project(
  'Nix',
  'cpp',
  version : files('.version'),
  subproject_dir : 'src',
  meson_version : '>= 1.8',
)

# Internal Libraries
subproject('libutil')
subproject('libstore')
subproject('libfetchers')
subproject('libexpr')
subproject('libflake')
subproject('libmain')
subproject('libcmd')

# External C wrapper libraries
subproject('libutil-c')
subproject('libstore-c')
subproject('libfetchers-c')
subproject('libexpr-c')
subproject('libflake-c')
subproject('libmain-c')

# Executables
subproject('nix')

if host_machine.system() == 'linux'
  subproject('nswrapper')
endif

# Docs
if get_option('doc-gen')
  subproject('internal-api-docs')
  subproject('external-api-docs')
  if meson.can_run_host_binaries()
    subproject('nix-manual')
  endif
endif

# Testing
unit_tests = get_option('unit-tests')
fuzzers = get_option('fuzzers')

if unit_tests
  subproject('libutil-test-support')
endif

if unit_tests or fuzzers
  subproject('libutil-tests')
endif

if unit_tests
  subproject('libstore-test-support')
endif

if unit_tests or fuzzers
  subproject('libstore-tests')
endif

if unit_tests
  subproject('libfetchers-tests')
  subproject('libexpr-test-support')
endif

if unit_tests or fuzzers
  subproject('libexpr-tests')
endif

if unit_tests
  subproject('libflake-tests')
endif

if get_option('functional-tests')
  subproject('nix-functional-tests')
endif

if get_option('json-schema-checks')
  subproject('json-schema-checks')
endif

# Static Analysis
# Build the custom clang-tidy plugin if LLVM is available.
# required: false → gracefully skipped if dependency('LLVM') fails.
clang_tidy_plugin_sp = subproject('clang-tidy-plugin', required : false)
subdir('nix-meson-build-support/common/clang-tidy')
