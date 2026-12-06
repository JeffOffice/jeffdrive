#!/usr/bin/env python3
"""Tests of tools/macho_deps.py on made-up otool output (otool, lipo, and Mach-O files exist only on a Mac): python3 -I tools/test_macho_deps.py"""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import macho_deps as m

OTOOL_L = """Contents/MacOS/JeffDrive:
\t@rpath/QtWidgets.framework/Versions/A/QtWidgets (compatibility version 6.8.0, current version 6.8.3)
\t/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib (compatibility version 3.0.0, current version 3.0.0)
\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0, current version 1351.0.0)
\t/System/Library/Frameworks/Security.framework/Versions/A/Security (compatibility version 1.0.0, current version 61040.0.0)
"""
OTOOL_LOAD = """Load command 5
          cmd LC_RPATH
      cmdsize 40
         path @executable_path/../Frameworks (offset 12)
Load command 6
          cmd LC_RPATH
      cmdsize 64
         path /Users/Shared/jo-qt/6.11.3/macos/lib (offset 12)
Load command 7
          cmd LC_BUILD_VERSION
      cmdsize 32
     platform 1
        minos 13.0
          sdk 15.0
"""


class T(unittest.TestCase):
    def test_parsers(self):
        self.assertEqual(len(m.parse_libs(OTOOL_L)), 4)
        self.assertEqual(m.parse_rpaths(OTOOL_LOAD), ['@executable_path/../Frameworks', '/Users/Shared/jo-qt/6.11.3/macos/lib'])
        self.assertEqual(m.parse_minos(OTOOL_LOAD), ['13.0'])
        self.assertEqual(m.parse_id('x:\n@rpath/QtCore.framework/Versions/A/QtCore\n'), '@rpath/QtCore.framework/Versions/A/QtCore')
        self.assertEqual(m.parse_id('x (architecture arm64):\n/abs/x.dylib\nx (architecture x86_64):\n/abs/x.dylib\n'), '/abs/x.dylib')
        self.assertEqual(m.parse_minos('cmd LC_VERSION_MIN_MACOSX\n  version 12.0\n'), ['12.0'])

    def bundle(self, root, libs, load, ident=None):
        for d in ('Contents/MacOS', 'Contents/Frameworks/QtWidgets.framework/Versions/A'):
            os.makedirs(os.path.join(root, d))
        for f in ('Contents/MacOS/JeffDrive', 'Contents/Frameworks/QtWidgets.framework/Versions/A/QtWidgets'):
            with open(os.path.join(root, f), 'wb') as fh:
                fh.write(b'\xcf\xfa\xed\xfe' + b'\0' * 12)
        tools = {'libs': lambda p: libs, 'id': lambda p: 'x:\n' + (ident or '@rpath/x') + '\n' if p.endswith('QtWidgets') else 'x:\n', 'load': lambda p: load, 'archs': lambda p: 'arm64\n'}
        return tools

    def test_system_prefix_is_tested_on_the_normalized_path(self):
        for lib, ok in (('/usr/lib/libSystem.B.dylib', True), ('/System/Library/Frameworks/Security.framework/Versions/A/Security', True),
                        ('/usr/lib/../x/libevil.dylib', False), ('/usr/lib/../../tmp/libevil.dylib', False),
                        ('/System/../tmp/libevil.dylib', False), ('//usr/lib/libx.dylib', False), ('/usr/lib/./libz.1.dylib', True)):
            with tempfile.TemporaryDirectory() as t:
                root = os.path.join(t, 'A.app')
                tools = self.bundle(root, 'x:\n\t%s (compatibility version 1.0.0, current version 1.0.0)\n' % lib, 'Load command 1\n      cmd LC_BUILD_VERSION\n        minos 13.0\n')
                problems, files, archs, newest = m.check_bundle(root, None, '13.0', tools)
                self.assertEqual('neither the system' in '\n'.join(problems), not ok, lib)

    def test_bad_bundle_is_refused(self):
        with tempfile.TemporaryDirectory() as t:
            root = os.path.join(t, 'A.app')
            tools = self.bundle(root, OTOOL_L, OTOOL_LOAD)
            problems, files, archs, newest = m.check_bundle(root, None, '13.0', tools)
            text = '\n'.join(problems)
            self.assertIn('libssl.3.dylib, which is neither', text)       # Homebrew's OpenSSL
            self.assertIn('run path /Users/Shared/jo-qt', text)           # the Qt folder's run path
            self.assertNotIn('QtWidgets.framework/Versions/A/QtWidgets, which', text)   # found through the rpath
            self.assertEqual(archs, ['arm64'])

    def test_good_bundle_passes_and_minos_and_allowlist_are_checked(self):
        good_libs = OTOOL_L.replace('/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib', '/usr/lib/libz.1.dylib')
        good_load = OTOOL_LOAD.split('Load command 6')[0] + 'Load command 7\n          cmd LC_BUILD_VERSION\n        minos 13.0\n'
        with tempfile.TemporaryDirectory() as t:
            root = os.path.join(t, 'A.app')
            tools = self.bundle(root, good_libs, good_load)
            allow = ['MacOS/JeffDrive', 'Frameworks/QtWidgets.framework/Versions/A/QtWidgets']
            problems, files, archs, newest = m.check_bundle(root, allow, '13.0', tools)
            self.assertEqual(problems, [])
            self.assertEqual(newest, '13.0')
            problems, *_ = m.check_bundle(root, allow[:1], '13.0', tools)
            self.assertEqual(len(problems), 1)
            self.assertIn('not on packaging/macos/allowed-libs.txt', problems[0])
            problems, *_ = m.check_bundle(root, allow + ['PlugIns/platforms/libqcocoa.dylib'], '13.0', tools)
            self.assertIn('is not in the bundle', problems[0])
            problems, *_ = m.check_bundle(root, allow, '12.0', tools)
            self.assertIn('needs macOS 13.0, newer than 12.0', problems[0])

    def test_absolute_install_name_is_refused(self):
        good_load = OTOOL_LOAD.split('Load command 6')[0]
        with tempfile.TemporaryDirectory() as t:
            root = os.path.join(t, 'A.app')
            tools = self.bundle(root, OTOOL_L.replace('/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib', '/usr/lib/libz.1.dylib'), good_load, ident='/opt/homebrew/lib/x.dylib')
            problems, *_ = m.check_bundle(root, None, None, tools)
            self.assertTrue(any('install name /opt/homebrew/lib/x.dylib' in p for p in problems))

    def test_static_libraries_built_for_a_newer_macos_are_refused(self):
        def otool(minos_b):
            return ('Archive : /x/libssl.a\n/x/libssl.a(libssl-lib-a.o):\nLoad command 1\n          cmd LC_BUILD_VERSION\n        minos 13.0\n'
                    '/x/libssl.a(libssl-lib-b.o):\nLoad command 1\n          cmd LC_BUILD_VERSION\n        minos %s\n' % minos_b)
        problems, n = m.check_archive('/x/libssl.a', '13.0', {'load': lambda p: otool('13.0')})
        self.assertEqual((problems, n), ([], 2))
        problems, n = m.check_archive('/x/libssl.a', '13.0', {'load': lambda p: otool('27.0')})
        self.assertEqual(n, 2)
        self.assertEqual(len(problems), 1)
        self.assertIn('libssl-lib-b.o) was built for macOS 27.0, newer than 13.0', problems[0])
        problems, n = m.check_archive('/x/e.a', '13.0', {'load': lambda p: 'not an archive\n'})
        self.assertIn('holds no object files', problems[0])


if __name__ == '__main__':
    unittest.main()
