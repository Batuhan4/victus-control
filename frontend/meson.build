datadir = join_paths(get_option('prefix'), get_option('datadir'))
applicationsdir = join_paths(datadir, 'applications')
iconscalabledir = join_paths(datadir, 'icons', 'hicolor', 'scalable', 'apps')
pixmapsdir = join_paths(datadir, 'pixmaps')

executable('victus-control',
  sources: ['src/main.cpp', 'src/keyboard.cpp', 'src/fan.cpp', 'src/about.cpp', 'src/socket.cpp', 'src/style.cpp', 'src/gauges.cpp', 'src/charts.cpp', 'src/problem.cpp'],
  dependencies: [dependency('gtk4'), dependency('threads')],
  cpp_args: ['-DDATADIR="' + datadir + '"'],
  install: true,
  install_dir: get_option('bindir'))

frontend_charts_test = executable(
  'frontend-charts-test',
  sources: ['tests/charts_test.cpp', 'src/charts.cpp'],
  include_directories: include_directories('src'),
  dependencies: [dependency('gtk4')],
  install: false)

test('frontend-charts', frontend_charts_test)

# Needs a display; xvfb-run provides one where there is none.
frontend_controls_test = executable(
  'frontend-controls-test',
  sources: ['tests/controls_test.cpp', 'src/keyboard.cpp', 'src/fan.cpp', 'src/socket.cpp', 'src/gauges.cpp', 'src/charts.cpp'],
  include_directories: include_directories('src'),
  dependencies: [dependency('gtk4'), dependency('threads')],
  cpp_args: ['-DVICTUS_SOCKET_PATH="victus-test.sock"'],
  install: false)

xvfb_run = find_program('xvfb-run', required: false)

foreach scenario : ['edit-during-support', 'edit-during-mode', 'edit-during-target', 'edit-before-reload',
                    'close-before-rest', 'close-before-mode', 'enter-manual-with-second-fan-high',
                    'close-before-fan1', 'close-in-gap',
                    'mode-cycle', 'failed-mode', 'failed-speed', 'failed-fan2', 'older-backend', 'older-backend-manual-speed',
                    'reply-truncated', 'reply-oversized', 'reply-missing',
                    'speed-then-off', 'close-before-speed',
                    'colours-single-animated', 'colours-single-solid',
                    'colours-four-animated', 'colours-four-solid',
                    'rainbow-to-breathe', 'dark-breathe', 'dark-breathe-older', 'dark-solid-to-breathe',
                    'phase-while-off']
  if xvfb_run.found()
    test('frontend-' + scenario, xvfb_run, args: ['-a', frontend_controls_test, scenario],
         env: ['GDK_BACKEND=x11', 'GSK_RENDERER=cairo'], timeout: 60)
  else
    test('frontend-' + scenario, frontend_controls_test, args: [scenario], timeout: 60)
  endif
endforeach

install_data(
	'victus-control.desktop',
	install_dir: applicationsdir
)

install_data(
	'victus-icon.svg',
	install_dir: iconscalabledir
)

install_data(
	'victus-icon.svg',
	install_dir: pixmapsdir
)
