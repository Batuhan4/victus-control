executable('victus-backend',
  sources: ['src/effects.cpp', 'src/effects.hpp', 'src/fan.cpp', 'src/fan.hpp', 'src/keyboard.cpp', 'src/keyboard.hpp', 'src/main.cpp', 'src/util.cpp', 'src/util.hpp', 'src/validation.cpp', 'src/validation.hpp'],
  dependencies: [dependency('threads')],
  install: true,
  install_dir: get_option('bindir'))

backend_validation_test = executable(
  'backend-validation-test',
  sources: ['tests/validation_test.cpp', 'src/validation.cpp', 'src/validation.hpp'],
  include_directories: include_directories('src'),
  install: false)

test('backend-validation', backend_validation_test)

backend_fan_support_test = executable(
  'backend-fan-support-test',
  sources: ['tests/fan_support_test.cpp', 'src/fan.cpp', 'src/fan.hpp', 'src/util.cpp', 'src/util.hpp', 'src/validation.cpp', 'src/validation.hpp'],
  include_directories: include_directories('src'),
  dependencies: [dependency('threads')],
  install: false)

test('backend-fan-support', backend_fan_support_test)

backend_fan_restore_test = executable(
  'backend-fan-restore-test',
  sources: ['tests/fan_restore_test.cpp', 'src/fan.cpp', 'src/validation.cpp'],
  include_directories: include_directories('src'),
  dependencies: [dependency('threads')],
  link_args: ['-Wl,--wrap=execv'],
  install: false)

foreach scenario : ['manual', 'restore-mode-switch', 'restore-client-speed', 'incomplete',
                    'rejected', 'save', 'mode-switch', 'default']
  test('backend-fan-restore-' + scenario, backend_fan_restore_test, args: [scenario])
endforeach

# The two-fan commands, through the real command handler and fan controller.
backend_fan_pair_test = executable(
  'backend-fan-pair-test',
  sources: ['tests/fan_pair_test.cpp', 'src/effects.cpp', 'src/fan.cpp', 'src/keyboard.cpp', 'src/validation.cpp'],
  include_directories: include_directories('src'),
  dependencies: [dependency('threads')],
  link_args: ['-Wl,--wrap=execv'],
  install: false)

foreach scenario : ['client-gone', 'mode-cycle', 'newer-pair', 'newer-fan1', 'newer-fan2',
                    'manual-again', 'failed-mode', 'failed-pair', 'failed-after-cycle',
                    'failed-newer-fan2', 'rejected-fan1', 'rejected-fan2', 'rejected-later', 'invalid',
                    'manual-again-during-update', 'legacy-fan1-during-update', 'manual-again-after-failure',
                    'failed-exit-better-auto', 'rapid-pairs', 'shutdown-in-gap']
  test('backend-fan-pair-' + scenario, backend_fan_pair_test, args: [scenario], timeout: 60)
endforeach

backend_effect_color_test = executable(
  'backend-effect-color-test',
  sources: ['tests/effect_color_test.cpp', 'src/effects.cpp', 'src/validation.cpp'],
  include_directories: include_directories('src'),
  dependencies: [dependency('threads')],
  install: false)

test('backend-effect-color', backend_effect_color_test)

install_data(
	'victus-backend.service',
	install_dir: '/etc/systemd/system'
)

install_data(
    'victus-healthcheck.service',
    install_dir: '/etc/systemd/system'
)

install_data(
    'victus-healthcheck.sh',
    install_dir: '/usr/lib/victus-control',
    install_mode: 'rwxr-xr-x'
)

install_data(
    'victus-control.rules',
    install_dir: '/etc/udev/rules.d'
)

install_data(
    'victus-control.tmpfiles',
    install_dir: '/etc/tmpfiles.d',
    rename: 'victus-control.conf'
)
