project(
  'nix-store',
  'cpp',
  version : files('.version'),
  default_options : [
    'cpp_std=c++23',
    # TODO(Qyriad): increase the warning level
    'warning_level=1',
    'errorlogs=true', # Please print logs for tests that fail
    'localstatedir=/nix/var',
  ],
  meson_version : '>= 1.8',
  license : 'LGPL-2.1-or-later',
)

cxx = meson.get_compiler('cpp')

subdir('nix-meson-build-support/deps-lists')

configdata_pub = configuration_data()
configdata_priv = configuration_data()

# TODO rename, because it will conflict with downstream projects
configdata_priv.set_quoted('PACKAGE_VERSION', meson.project_version())

subdir('nix-meson-build-support/default-system-cpu')

# Used in public header.
configdata_pub.set_quoted(
  'NIX_LOCAL_SYSTEM',
  nix_system_cpu + '-' + host_machine.system(),
  description : 'This is the system name Nix expects for local running instance of Nix.\n\n' + 'See the "system" setting for additional details',
)

deps_private_maybe_subproject = []
deps_public_maybe_subproject = [
  dependency('nix-util'),
]
subdir('nix-meson-build-support/subprojects')

can_link_symlink = false
native_ln = find_program('ln', required : false, native : true)
if native_ln.found()
  run_command(
    native_ln,
    '-s',
    meson.project_build_root() / '__nothing_link_target',
    meson.project_build_root() / '__nothing_symlink',
    # native doesn't allow dangling symlinks, which the tests require
    env : {'MSYS' : 'winsymlinks:lnk'},
    check : true,
  )
  can_link_symlink = run_command(
    native_ln,
    meson.project_build_root() / '__nothing_symlink',
    meson.project_build_root() / '__nothing_hardlink',
    check : false,
  ).returncode() == 0
  run_command(
    'rm',
    '-f',
    meson.project_build_root() / '__nothing_symlink',
    meson.project_build_root() / '__nothing_hardlink',
    check : true,
  )
endif
summary('can hardlink to symlink', can_link_symlink, bool_yn : true)
configdata_priv.set('CAN_LINK_SYMLINK', can_link_symlink.to_int())

# Check for each of these functions, and create a define like `#define HAVE_POSIX_FALLOCATE 1`.
check_funcs = [
  'posix_fallocate',
  'statvfs',
  'open_tree',
  'move_mount',
  'mount_setattr',
]
foreach funcspec : check_funcs
  define_name = 'HAVE_' + funcspec.underscorify().to_upper()
  define_value = cxx.has_function(funcspec).to_int()
  configdata_priv.set(define_name, define_value)
endforeach

if host_machine.system() == 'linux'
  has_landlock = cxx.has_header('linux/landlock.h')
  configdata_priv.set('HAVE_LANDLOCK', has_landlock.to_int())
endif

has_acl_support = cxx.has_header('sys/xattr.h') and cxx.has_function(
  'llistxattr',
) and cxx.has_function(
  'lremovexattr',
)
# Used in public header. Affects ABI!
configdata_pub.set(
  'NIX_SUPPORT_ACL',
  has_acl_support.to_int(),
  description : 'FIXME: It\'s a bit peculiar that this needs to be exposed. The reason is that that it effects whether the settings struct in a header has a particular field. This is also odd, because it means when there is no ACL support one will just get an "unknown setting" warning from their configuration.',
)

if host_machine.system() == 'windows'
  wsock32 = cxx.find_library('wsock32')
  deps_private_no_pkgconfig += [ wsock32 ]
endif

subdir('nix-meson-build-support/libatomic')

boost = dependency(
  'boost',
  modules : [
    'container',
    # Stackful coroutines (`asio::spawn`) for in-process remote builds.
    # `nix-util` depends on it too, but not through its pkg-config file.
    'context',
    # Shouldn't list, because can header-only, and Meson currently looks for libs
    #'regex',
    'url',
  ],
  include_type : 'system',
  # The same floor as nix-util's. The in-process remote builder needs at
  # least 1.80 for `asio::spawn` with completion tokens and cancellation.
  version : '>=1.93.0',
)
# boost is a public dependency, but not a pkg-config dependency unfortunately.
deps_public_no_pkgconfig += boost

# This is quite new, but curl has a bunch of known issues with write pausing and decompression.
# Please use libcurl >= 8.17. See https://github.com/curl/curl/issues/19334, https://github.com/curl/curl/issues/16280, https://github.com/curl/curl/issues/16955 if in doubt.
# Patch out this check at your own risk.
curl = dependency('libcurl', 'curl', version : '>= 8.17.0')

deps_private += curl

# seccomp only makes sense on Linux
is_linux = host_machine.system() == 'linux'
seccomp_required = get_option('seccomp-sandboxing')
if not is_linux and seccomp_required.enabled()
  warning('Force-enabling seccomp on non-Linux does not make sense')
endif
seccomp = dependency(
  'libseccomp',
  'seccomp',
  required : seccomp_required,
  version : '>=2.5.5',
)
if is_linux and not seccomp.found()
  warning(
    'Sandbox security is reduced because libseccomp has not been found! Please provide libseccomp if it supports your CPU architecture.',
  )
endif
configdata_priv.set('HAVE_SECCOMP', seccomp.found().to_int())
deps_private += seccomp

if host_machine.system() == 'freebsd'
  # libjail is not in freebsd.libc, but there's no discovery mechanism
  libjail = declare_dependency(link_args : [ '-ljail' ])
  deps_private_no_pkgconfig += libjail
endif

nlohmann_json = dependency('nlohmann_json', version : '>= 3.9')
deps_public += nlohmann_json

sqlite = dependency('sqlite3', 'sqlite', version : '>=3.6.19')
deps_private += sqlite

s3_aws_auth = get_option('s3-aws-auth')
aws_crt_cpp = dependency(
  'aws-crt-cpp',
  required : s3_aws_auth,
  method : 'cmake',
  modules : [ 'AWS::aws-crt-cpp' ],
)

if s3_aws_auth.enabled()
  deps_private_no_pkgconfig += aws_crt_cpp
endif

configdata_pub.set('NIX_WITH_AWS_AUTH', s3_aws_auth.enabled().to_int())

busybox = find_program(get_option('sandbox-shell'), required : false)

if get_option('embedded-sandbox-shell')
  configdata_priv.set_quoted('SANDBOX_SHELL', '__embedded_sandbox_shell__')
  configdata_priv.set_quoted('EMBEDDED_SANDBOX_SHELL_PATH', busybox.full_path())
  configdata_priv.set('HAVE_EMBEDDED_SANDBOX_SHELL', 1)
elif busybox.found()
  configdata_priv.set_quoted('SANDBOX_SHELL', busybox.full_path())
  configdata_priv.set('HAVE_EMBEDDED_SANDBOX_SHELL', 0)
endif

fs = import('fs')

prefix = get_option('prefix')
# For each of these paths, assume that it is relative to the prefix unless
# it is already an absolute path (which is the default for store-dir, localstatedir, and log-dir).
path_opts = [
  # Meson built-ins.
  'mandir',
  'libdir',
  'includedir',
  'libexecdir',
  'localstatedir',
  # Homecooked Nix directories.
  'store-dir',
  'log-dir',
]
# For your grepping pleasure, this loop sets the following variables that aren't mentioned
# literally above:
# store_dir
# log_dir
# profile_dir
foreach optname : path_opts
  varname = optname.replace('-', '_')
  path = get_option(optname)
  if fs.is_absolute(path)
    set_variable(varname, path)
  else
    set_variable(varname, prefix / path)
  endif
endforeach

# sysconfdir doesn't get anything installed to directly, and is only used to
# tell Nix where to look for nix.conf, so it doesn't get appended to prefix.
if host_machine.system() != 'windows'
  sysconfdir = get_option('sysconfdir')
  if not fs.is_absolute(sysconfdir)
    sysconfdir = '/' / sysconfdir
  endif
endif

# Aside from prefix itself, each of these was made into an absolute path
# by joining it with prefix, unless it was already an absolute path
# (which is the default for store-dir, localstatedir, and log-dir).
configdata_priv.set_quoted('NIX_STORE_DIR', store_dir)
# On Windows, NIX_STATE_DIR, NIX_LOG_DIR, and NIX_CONF_DIR are determined at
# runtime using the Windows known folders API (FOLDERID_ProgramData), so we
# don't define them at compile time.
if host_machine.system() != 'windows'
  configdata_priv.set_quoted('NIX_STATE_DIR', localstatedir / 'nix')
  configdata_priv.set_quoted('NIX_LOG_DIR', log_dir)
  configdata_priv.set_quoted('NIX_CONF_DIR', sysconfdir / 'nix')
endif

lsof_program = get_option('lsof-program')
if lsof_program == ''
  lsof = find_program('lsof', required : false)
  # Just look up on the PATH if not found at build time
  lsof_program = lsof.found() ? lsof.full_path() : 'lsof'
endif
configdata_priv.set_quoted('LSOF', lsof_program)

configdata_priv.set_quoted('SSH_PROGRAM', get_option('ssh-program'))

config_priv_h = configure_file(
  configuration : configdata_priv,
  output : 'store-config-private.hh',
)

subdir('nix-meson-build-support/common')

sources = files(
  'binary-cache-store.cc',
  'build-result.cc',
  'build/build-log.cc',
  'build/derivation-builder-impl.cc',
  'build/derivation-builder.cc',
  'build/derivation-building-goal.cc',
  'build/derivation-check.cc',
  'build/derivation-env-desugar.cc',
  'build/derivation-goal.cc',
  'build/derivation-resolution-goal.cc',
  'build/derivation-trampoline-goal.cc',
  'build/derived-output-goal.cc',
  'build/build-trace-trampoline-goal.cc',
  'build/build-trace-entry-substitution-goal.cc',
  'build/entry-points.cc',
  'build/goal.cc',
  'build/store-object-substitution-goal.cc',
  'build/worker.cc',
  'builtins/buildenv.cc',
  'builtins/fetchurl.cc',
  'builtins/unpack-channel.cc',
  'common-protocol.cc',
  'common-ssh-store-config.cc',
  'content-address.cc',
  'daemon.cc',
  'derivation/aterm.cc',
  'derivation/full-inputs.cc',
  'derivation/json.cc',
  'derivation/masked.cc',
  'derivation/options.cc',
  'derivation/output.cc',
  'derivation/resolution.cc',
  'derivation/structured-attrs.cc',
  'derivations.cc',
  'derived-path-map.cc',
  'derived-path.cc',
  'downstream-placeholder.cc',
  'dummy-store.cc',
  'export-import.cc',
  'filetransfer.cc',
  'gc.cc',
  'globals.cc',
  'http-binary-cache-store.cc',
  'indirect-root-store.cc',
  'keys.cc',
  'legacy-ssh-store.cc',
  'local-binary-cache-store.cc',
  'local-fs-store.cc',
  'local-gc.cc',
  'local-overlay-store.cc',
  'local-store.cc',
  'log-store.cc',
  'machine-selection.cc',
  'machines.cc',
  'make-content-addressed.cc',
  'misc.cc',
  'names.cc',
  'nar-info-disk-cache.cc',
  'nar-info.cc',
  'optimise-store.cc',
  'outputs-query.cc',
  'outputs-spec.cc',
  'path-info.cc',
  'path-references.cc',
  'path-with-outputs.cc',
  'path.cc',
  'pathlocks.cc',
  'posix-fs-canonicalise.cc',
  'profiles.cc',
  'realisation.cc',
  'references.cc',
  'register-library-versions.cc',
  'remote-fs-accessor.cc',
  'remote-store.cc',
  'restricted-store.cc',
  's3-binary-cache-store.cc',
  's3-url.cc',
  'serve-protocol-connection.cc',
  'serve-protocol.cc',
  'sqlite.cc',
  'ssh-store.cc',
  'ssh.cc',
  'store-api.cc',
  'store-dir-config.cc',
  'store-reference.cc',
  'store-registration.cc',
  'submit-store.cc',
  'substituter.cc',
  'uds-remote-store.cc',
  'worker-protocol-connection.cc',
  'worker-protocol.cc',
)

# AWS credentials code requires AWS CRT, so only compile when enabled
if s3_aws_auth.enabled()
  sources += files('aws-creds.cc')
endif

subdir('include/nix/store')

if host_machine.system() == 'linux'
  subdir('linux')
endif

if host_machine.system() == 'freebsd'
  subdir('freebsd')
endif

if host_machine.system() == 'darwin'
  subdir('darwin')
endif

if host_machine.system() == 'windows'
  subdir('windows')
else
  subdir('unix')
endif

subdir('nix-meson-build-support/export-all-symbols')
subdir('nix-meson-build-support/windows-version')

this_library = library(
  'nixstore',
  sources,
  config_priv_h,
  soversion : nix_soversion,
  dependencies : deps_public + deps_private + deps_public_no_pkgconfig + deps_private_no_pkgconfig,
  include_directories : include_dirs,
  link_args : linker_export_flags,
  prelink : true, # For C++ static initializers
  install : true,
  cpp_pch : do_pch ? [ 'pch/precompiled-headers.hh' ] : [],
)

install_headers(headers, subdir : 'nix/store', preserve_path : true)

libraries_private = []

extra_pkg_config_variables = {
  'storedir' : get_option('store-dir'),
  'localstatedir' : get_option('localstatedir'),
}

subdir('nix-meson-build-support/export')
