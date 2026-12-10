git_test_conf = configuration_data()
# TODO: Once we support sha256, make this a loop that adds 'git-sha1' and 'git-sha256'
# set suites.
git_test_conf.set('GIT_OBJECT_FORMAT', 'sha1')

git_test_common = configure_file(
  input : 'common.sh.in',
  output : 'common.sh',
  configuration : git_test_conf,
)

suites += {
  'name' : 'git',
  'deps' : [],
  'tests' : [
    'exact-rev-fetch-bucketed-refs.sh',
    'packed-refs-no-cache.sh',
    'symlinked-repo.sh',
    'simple.sh',
    'rev.sh',
    'refs.sh',
    'shallow.sh',
    'submodules.sh',
    'verified-fetches.sh',
  ],
  'workdir' : meson.current_source_dir(),
  'env' : {'BASH_ENV' : git_test_common.full_path()},
}
