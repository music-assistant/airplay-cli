"""Decode the native client's actual session SETUP bodies with plistlib."""

import os
import plistlib
import subprocess
import sys
import unittest


CLIENT = sys.argv.pop(1)
RELAY_KEYS = ("senderSupportsRelay", "isMultiSelectAirPlay")


class SessionSetupTest(unittest.TestCase):
    def test_control_relay_fields(self):
        cases = (
            ("PTP", "AudioAccessory5,1", {}, False, True),
            ("NTP", "AudioAccessory5,1", {}, False, False),
            ("PTP", "AudioAccessory5,1", {"CLIAIRPLAY_CONTROL_RELAY": "0"}, False, False),
            ("PTP", "AudioAccessory5,1", {"CLIAIRPLAY_MRP": "0"}, False, False),
            ("PTP", "AppleTV11,1", {}, False, False),
            ("PTP", "AppleTV11,1", {}, True, True),
            ("NTP", "AppleTV11,1", {}, True, False),
        )
        for protocol, model, overrides, shared_group, enabled in cases:
            with self.subTest(
                protocol=protocol,
                model=model,
                overrides=overrides,
                shared_group=shared_group,
            ):
                env = os.environ.copy()
                env.pop("CLIAIRPLAY_CONTROL_RELAY", None)
                env.pop("CLIAIRPLAY_MRP", None)
                env.update(overrides)
                args = [CLIENT, "--session-setup", protocol, model]
                if shared_group:
                    args.append("shared-group")
                body = subprocess.check_output(args, env=env)
                setup = plistlib.loads(body)
                self.assertEqual(setup["timingProtocol"], protocol)
                self.assertEqual(setup["sessionUUID"], "test-session")
                if protocol == "PTP":
                    self.assertEqual(setup["groupUUID"], "test-group")
                    # SETPEERSX reuses the timing peer ID stored on the session.
                    self.assertEqual(setup["timingPeerInfo"]["ID"], "test-peer")
                for key in RELAY_KEYS:
                    if enabled:
                        self.assertIs(setup[key], True)
                    else:
                        self.assertNotIn(key, setup)


if __name__ == "__main__":
    unittest.main()
