foreach git_oid_algo : [ 'sha1', 'sha256' ]
  git_test_conf = configuration_data()
  git_test_conf.set('GIT_OBJECT_FORMAT', git_oid_algo)

  git_test_common = configure_file(
    input : 'common.sh.in',
    output : 'common-@0@.sh'.format(git_oid_algo),
    configuration : git_test_conf,
  )

  suites += {
    'name' : 'git-' + git_oid_algo,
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
endforeach
