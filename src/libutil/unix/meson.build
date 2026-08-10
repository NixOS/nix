include_dirs += include_directories('.')

configdata_unix = configuration_data()

configdata_unix.set(
  'HAVE_DECL_AT_SYMLINK_NOFOLLOW',
  cxx.has_header_symbol('fcntl.h', 'AT_SYMLINK_NOFOLLOW').to_int(),
  description : 'Optionally used for changing the files and symlinks.',
)

configdata_unix.set(
  'HAVE_F_GETPATH',
  cxx.has_header_symbol('fcntl.h', 'F_GETPATH').to_int(),
  description : 'Optionally used for getting the path of a file descriptor (macOS).',
)

# Check for each of these functions, and create a define like `#define
# HAVE_CLOSE_RANGE 1`.
check_funcs_unix = [
  [
    'close_range',
    'For closing many file descriptors after forking.',
  ],
  [
    'closefrom',
    'For closing many file descriptors after forking.',
  ],
  [
    'lutimes',
    'Optionally used for changing the mtime of symlinks.',
  ],
  [
    'pipe2',
    'Optionally used for creating pipes on Unix.',
  ],
  [
    'strsignal',
    'Optionally used to get more information about processes failing due to a signal on Unix.',
  ],
  [
    'sysconf',
    'Optionally used to try to close more file descriptors (e.g. before forking) on Unix.',
  ],
  [
    'utimensat',
    'Optionally used for changing the mtime of files and symlinks.',
  ],
]
foreach funcspec : check_funcs_unix
  define_name = 'HAVE_' + funcspec[0].underscorify().to_upper()
  define_value = cxx.has_function(funcspec[0]).to_int()
  configdata_unix.set(define_name, define_value, description : funcspec[1])
endforeach

# Detects the Linux signature of the copy_file_range.
have_copy_file_range = cxx.links(
  '''#include <unistd.h>
int main() {
  static_assert(sizeof(off_t) == 8);
  copy_file_range(0, nullptr, 0, nullptr, 0, 0);
}
  ''',
  name : 'have copy_file_range',
)

configdata_unix.set(
  'HAVE_COPY_FILE_RANGE',
  have_copy_file_range.to_int(),
  description : 'Optionally used for optimised file copying',
)

fs = import('fs')
prefix = get_option('prefix')
util_libexecdir = get_option('libexecdir') / 'nix'

if not fs.is_absolute(util_libexecdir)
  util_libexecdir = prefix / util_libexecdir
endif

configdata_unix.set_quoted('UTIL_LIBEXEC_DIR', util_libexecdir)

subdir('libexec')

config_unix_priv_h = configure_file(
  configuration : configdata_unix,
  output : 'util-unix-config-private.hh',
)
sources += config_unix_priv_h

sources += files(
  'current-process.cc',
  'environment-variables.cc',
  'file-descriptor.cc',
  'file-system-at.cc',
  'file-system.cc',
  'processes.cc',
  'signals.cc',
  'users.cc',
  'xdg-dirs.cc',
)

subdir('include/nix/util')
