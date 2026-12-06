#!/usr/bin/env python3
"""Tests of tools/manifest_texts.py, the owners rule tools/check_dmg.sh uses on a Mac, on the repository's own files: python3 -I tools/test_manifest_texts.py"""
import json
import os
import sys
import unittest

here = os.path.dirname(os.path.abspath(__file__))
root = os.path.dirname(here)
sys.path.insert(0, here)
import manifest_texts as m

manifest = json.load(open(os.path.join(root, 'resources/licenses/manifest.json'), encoding='utf-8'))
ownersText = open(os.path.join(root, 'packaging/macos/macho-owners.txt'), encoding='utf-8').read()


def files(name):
    return [l.strip() for l in open(os.path.join(root, 'packaging/macos', name), encoding='utf-8') if l.strip() and not l.startswith('#')]


class T(unittest.TestCase):
    def test_every_allowed_file_has_owners_that_ship_on_macos(self):
        for f in files('allowed-libs.txt'):
            texts = m.owners(manifest, 'macos', ownersText, f)
            self.assertIn('QT-NOTICE.txt', texts)
            for t in texts:
                self.assertTrue(os.path.isfile(os.path.join(root, 'resources/licenses', t)), t)
        self.assertIn('openssl.txt', m.owners(manifest, 'macos', ownersText, 'MacOS/JeffDrive'))
        self.assertIn('curl.txt', m.owners(manifest, 'macos', ownersText, 'MacOS/JeffDrive'))

    def test_refusals(self):
        with self.assertRaisesRegex(ValueError, 'no part'):
            m.owners(manifest, 'macos', ownersText, 'Frameworks/libstray.dylib')
        with self.assertRaisesRegex(ValueError, 'not marked for macos'):
            m.owners(manifest, 'macos', 'Frameworks/*|icu\n', 'Frameworks/x')
        with self.assertRaisesRegex(ValueError, 'not a part'):
            m.owners(manifest, 'macos', 'Frameworks/*|nothing\n', 'Frameworks/x')


if __name__ == '__main__':
    unittest.main()
