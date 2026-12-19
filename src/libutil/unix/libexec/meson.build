kill_current_user_helper = executable(
  'kill-current-user',
  # Written in C to avoid carrying the whole libstdc++ dep and startup
  # overheads. It's simple enough as is.
  'kill-current-user.c',
  install : true,
  install_dir : get_option('libexecdir') / 'nix',
  override_options : [ 'b_sanitize=none' ],
)

if get_option('embed-exec-helpers')
  exec_helpers = [ kill_current_user_helper ]
  exec_helpers_custom_targets = []

  foreach helper : exec_helpers
    exec_helpers_custom_targets += custom_target(
      '@0@.generated'.format(helper.name()),
      input : helper,
      output : '@0@.generated'.format(helper.name()),
      command : [ 'touch', '@OUTPUT@' ],
    )
  endforeach

  configdata_unix.set('UTIL_EMBED_EXEC_HELPERS', 1)
  deps_private_no_pkgconfig += declare_dependency(
    sources : exec_helpers_custom_targets,
    compile_args : [ '--embed-dir=' + meson.current_build_dir() ],
  )
else
  fs = import('fs')
  prefix = get_option('prefix')
  util_libexecdir = get_option('libexecdir') / 'nix'

  if not fs.is_absolute(util_libexecdir)
    util_libexecdir = prefix / util_libexecdir
  endif

  configdata_unix.set('UTIL_EMBED_EXEC_HELPERS', 0)
  configdata_unix.set_quoted('UTIL_LIBEXEC_DIR', util_libexecdir)
endif

