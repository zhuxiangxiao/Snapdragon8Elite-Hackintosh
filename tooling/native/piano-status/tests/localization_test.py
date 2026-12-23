# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the user-visible strings requested by PianoStatus in both languages."""
from pathlib import Path
import re
import unittest

MENU = Path(__file__).resolve().parents[1]


class LocalizationTest(unittest.TestCase):
    def test_literal_lookups(self):
        keys = {key for source in MENU.glob('*.m')
                for key in re.findall(r'\bL(?:Pop)?\(@"([^"]+)"\)', source.read_text())}
        self.assertTrue(keys)
        for locale in ('en', 'zh-Hans'):
            table = MENU / f'{locale}.lproj/Localizable.strings'
            entries = re.findall(r'^"([^"]+)"\s*=\s*"(.+)";$', table.read_text(), re.MULTILINE)
            translations = dict(entries)
            with self.subTest(locale=locale):
                self.assertEqual(len(entries), len(translations), 'duplicate localization key')
                self.assertEqual(keys - translations.keys(), set())


if __name__ == '__main__':
    unittest.main()
