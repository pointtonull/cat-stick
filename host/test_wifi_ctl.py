import json
import unittest

import wifi_ctl


class ReadNetworksTest(unittest.TestCase):
    def test_a_list_of_networks_is_taken_as_it_is(self):
        text = json.dumps([{"ssid": "home", "password": "12345678"}, {"ssid": "open cafe"}])
        self.assertEqual(
            wifi_ctl.read_networks(text),
            [{"ssid": "home", "password": "12345678"}, {"ssid": "open cafe", "password": ""}],
        )

    def test_an_empty_list_clears(self):
        self.assertEqual(wifi_ctl.read_networks("[]"), [])

    def test_what_the_stick_would_refuse_is_refused_here(self):
        bad = [
            "not json",
            "{}",
            json.dumps([{"ssid": "n"}] * 2),
            json.dumps([{"ssid": f"n{i}"} for i in range(5)]),
            json.dumps([{"ssid": ""}]),
            json.dumps([{"ssid": "n" * 33}]),
            json.dumps([{"ssid": "é" * 17}]),  # 34 bytes
            json.dumps([{"ssid": "n", "password": "1234567"}]),
            json.dumps([{"ssid": "n", "password": "x" * 64}]),
            json.dumps([{"ssid": "n", "pass": "12345678"}]),
            json.dumps([{"ssid": 1}]),
        ]
        for text in bad:
            with self.subTest(text=text), self.assertRaises(ValueError):
                wifi_ctl.read_networks(text)

    def test_the_longest_name_and_password_pass(self):
        wifi_ctl.read_networks(json.dumps([{"ssid": "n" * 32, "password": "x" * 63}]))

    def test_an_error_never_quotes_a_password(self):
        with self.assertRaises(ValueError) as caught:
            wifi_ctl.read_networks(json.dumps([{"ssid": "n", "password": "short"}]))
        self.assertNotIn("short", str(caught.exception))


class DescribeTest(unittest.TestCase):
    def test_a_connected_status(self):
        lines = wifi_ctl.describe({"state": "connected", "ssid": "home", "rssi": -52, "ip": "192.168.1.9",
                                   "networks": ["home", "phone"], "max_networks": 4,
                                   "internal_free": 90000, "internal_free_before": 120000})
        self.assertEqual(lines[:4], ["state: connected", "ssid: home", "rssi: -52", "ip: 192.168.1.9"])
        self.assertIn("stored: home, phone (room for 4)", lines)

    def test_a_failed_status_says_why(self):
        lines = wifi_ctl.describe({"state": "failed", "reason": "auth", "disconnect_reason": 15, "networks": [],
                                   "max_networks": 4, "internal_free": 1, "internal_free_before": 2})
        self.assertIn("reason: auth", lines)
        self.assertIn("stored: none (room for 4)", lines)


if __name__ == "__main__":
    unittest.main()
