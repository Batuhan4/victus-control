project('victus-control', 'cpp', 'c',
  version: '1.3.0',
  default_options: ['cpp_std=c++20']
)

subdir('backend')
subdir('frontend')
subdir('hotkey')

# The Cinnamon applet is plain JavaScript; its tests need node.
node = find_program('node', required: false)
if node.found()
  test('cinnamon-applet', node, args: files('cinnamon-applet/tests/applet_test.js'))
endif
