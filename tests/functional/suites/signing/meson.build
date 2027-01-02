foreach key_type : [
  'ed25519',
  'ml-dsa-44',
  'ml-dsa-65',
  'ml-dsa-87',
  'ecdsa-p384',
  'ecdsa-p521',
]
  signing_test_conf = configuration_data()
  signing_test_conf.set('KEY_TYPE', key_type)

  signing_test_common = configure_file(
    input : 'common.sh.in',
    output : 'common-@0@.sh'.format(key_type),
    configuration : signing_test_conf,
  )

  suites += {
    'name' : 'signing-' + key_type,
    'deps' : [],
    'tests' : [
      'simple.sh',
    ],
    'workdir' : meson.current_source_dir(),
    'env' : {'BASH_ENV' : signing_test_common.full_path()},
  }
endforeach
