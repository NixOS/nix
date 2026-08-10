executable(
  'kill-current-user',
  # Written in C to avoid carrying the whole libstdc++ dep and startup
  # overheads. It's simple enough as is.
  'kill-current-user.c',
  install : true,
  install_dir : get_option('libexecdir') / 'nix',
)
