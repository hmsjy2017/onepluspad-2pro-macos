#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for image/pmset-defaults.sh standby powerd settings."""
import json
import os
from pathlib import Path
import plistlib
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / 'image/pmset-defaults.sh'


class PmsetDefaultsTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.fs = self.root / 'fs'
        (self.fs / 'Library/Preferences').mkdir(parents=True)
        self.bin = self.root / 'bin'
        self.bin.mkdir()
        self.state_json = self.root / 'mock_state.json'
        self._write_mocks()

    def _write_mocks(self):
        pmset = self.bin / 'pmset'
        pmset.write_text(f"""#!/usr/bin/env python3
import json, plistlib, sys
from pathlib import Path
state_path = Path({str(self.state_json)!r})
state = json.loads(state_path.read_text())
args = sys.argv[1:]
if args == ['-g', 'custom']:
    state['custom_calls'] += 1
    show_battery = state['custom_calls'] >= state.get('battery_ready_at', 1)
    if show_battery:
        print("Battery Power:")
        for k in state['offered_battery']:
            print(f" {{k:<20}} 0")
    print("AC Power:")
    for k in state['offered_ac']:
        print(f" {{k:<20}} 0")
    state_path.write_text(json.dumps(state))
    sys.exit(0)
flag, key, val = args
section = 'Battery Power' if flag == '-b' else 'AC Power'
state['applied'].append([flag, key, int(val)])
prefs = Path({str(self.fs / 'Library/Preferences/com.apple.PowerManagement.plist')!r})
doc = plistlib.loads(prefs.read_bytes()) if prefs.exists() else {{}}
entry = doc.setdefault(section, {{}})
if key == 'sleep':
    entry['System Sleep Timer'] = int(val)
elif key == 'displaysleep':
    entry['Display Sleep Timer'] = int(val)
else:
    entry[key] = int(val)
prefs.write_bytes(plistlib.dumps(doc))
state_path.write_text(json.dumps(state))
""")
        pmset.chmod(0o755)

        plutil = self.bin / 'plutil'
        plutil.write_text("""#!/usr/bin/env python3
import plistlib, sys
from pathlib import Path
# plutil -extract "<section>.<key>" raw -o - <file>
path = sys.argv[2]
file_arg = Path(sys.argv[-1])
section, key = path.split('.', 1)
doc = plistlib.loads(file_arg.read_bytes())
if section in doc and key in doc[section]:
    print(doc[section][key])
    sys.exit(0)
sys.exit(1)
""")
        plutil.chmod(0o755)

        logger = self.bin / 'logger'
        logger.write_text("#!/bin/sh\nexit 0\n")
        logger.chmod(0o755)

    def run_script(self, tries=3):
        env = dict(
            os.environ,
            PATH=f"{self.bin}:{os.environ['PATH']}",
            ERHAI_PMSET_ROOT=str(self.fs),
            ERHAI_PMSET_WAIT_TRIES=str(tries),
            ERHAI_PMSET_WAIT_SLEEP='0',
        )
        return subprocess.run(['/bin/sh', str(SCRIPT)], env=env, capture_output=True, text=True, check=True)

    def test_applies_battery_and_ac_after_waiting_for_battery_service(self):
        keys = ['sleep', 'displaysleep', 'hibernatemode', 'standby', 'autopoweroff', 'powernap', 'tcpkeepalive', 'womp']
        self.state_json.write_text(json.dumps({
            'custom_calls': 0,
            'battery_ready_at': 3,
            'offered_battery': keys,
            'offered_ac': keys,
            'applied': [],
        }))
        self.run_script(tries=5)
        state = json.loads(self.state_json.read_text())
        self.assertGreaterEqual(state['custom_calls'], 3)
        self.assertEqual(state['applied'], [
            ['-b', 'sleep', 5], ['-b', 'displaysleep', 2], ['-b', 'hibernatemode', 0],
            ['-b', 'standby', 0], ['-b', 'autopoweroff', 0], ['-b', 'powernap', 0],
            ['-b', 'tcpkeepalive', 0], ['-b', 'womp', 0],
            ['-c', 'sleep', 0], ['-c', 'displaysleep', 10], ['-c', 'hibernatemode', 0],
            ['-c', 'standby', 0], ['-c', 'autopoweroff', 0], ['-c', 'powernap', 0],
            ['-c', 'tcpkeepalive', 0], ['-c', 'womp', 0],
        ])
        # Second invocation is a no-op once both sources are settled.
        before = len(state['applied'])
        self.run_script(tries=1)
        self.assertEqual(len(json.loads(self.state_json.read_text())['applied']), before)

    def test_preserves_owner_configured_timers(self):
        prefs = self.fs / 'Library/Preferences/com.apple.PowerManagement.plist'
        prefs.write_bytes(plistlib.dumps({'Battery Power': {'System Sleep Timer': 15}}))
        keys = ['sleep', 'displaysleep', 'hibernatemode', 'powernap', 'tcpkeepalive']
        self.state_json.write_text(json.dumps({
            'custom_calls': 0,
            'battery_ready_at': 1,
            'offered_battery': keys,
            'offered_ac': keys,
            'applied': [],
        }))
        self.run_script(tries=1)
        applied = json.loads(self.state_json.read_text())['applied']
        self.assertFalse([item for item in applied if item[0] == '-b'])
        self.assertTrue([item for item in applied if item[0] == '-c'])
        doc = plistlib.loads(prefs.read_bytes())
        self.assertEqual(doc['Battery Power']['System Sleep Timer'], 15)


if __name__ == '__main__':
    unittest.main()
