"""The portal's mock must refuse logins the way WebConfigServer::handleLogin does."""
import argparse
from http.server import ThreadingHTTPServer
import hmac
import json
from pathlib import Path
import sys
import threading
import unittest
from unittest import mock
import urllib.error
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import webconfig_mock_server as portal  # noqa: E402


class MockLoginTest(unittest.TestCase):
    def setUp(self):
        portal.ST = portal.State(argparse.Namespace(setup=False, active_slots=5, board_cmds="", probe_delay=0))
        quiet = mock.patch.object(portal.Handler, "log_message", lambda *args: None)
        quiet.start()
        self.addCleanup(quiet.stop)
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), portal.Handler)
        threading.Thread(target=self.server.serve_forever, kwargs={"poll_interval": 0.01}, daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)

    def request(self, body=None):
        url = "http://127.0.0.1:%d/api/login" % self.server.server_port
        data = None if body is None else json.dumps(body).encode()
        try:
            with urllib.request.urlopen(urllib.request.Request(url, data), timeout=5) as reply:
                return reply.status, json.load(reply)
        except urllib.error.HTTPError as reply:
            with reply:
                return reply.code, json.load(reply)

    def login(self, password):
        nonce = self.request()[1]["nonce"]
        proof = hmac.digest(password.encode(), ("WebConfig login v1:" + nonce).encode(), "sha256").hex().upper()
        return self.request({"nonce": nonce, "proof": proof})[0]

    def test_five_wrong_passwords_lock_both_requests_until_the_time_is_up(self):
        spare = self.request()[1]["nonce"]
        self.assertEqual([self.login("wrong") for _ in range(5)], [401] * 5)
        self.assertEqual(self.request()[0], 429)
        self.assertEqual(self.request({"nonce": spare, "proof": "0" * 64})[0], 429)
        with portal.ST.lock:
            portal.ST.login_lock_until -= 30
        self.assertEqual(self.login(portal.ADMIN_PASSWORD), 200)

    def test_only_wrong_passwords_in_a_row_count(self):
        self.assertEqual([self.login("wrong") for _ in range(4)], [401] * 4)
        for _ in range(5):
            status, reply = self.request({"nonce": "0" * 32, "proof": "0" * 64})
            self.assertEqual((status, reply["retry"]), (409, True))
            self.assertEqual(self.request({"password": portal.ADMIN_PASSWORD})[0], 400)
        self.assertEqual(self.login(portal.ADMIN_PASSWORD), 200)
        self.assertEqual([self.login("wrong") for _ in range(4)], [401] * 4)
        self.assertEqual(self.login(portal.ADMIN_PASSWORD), 200)


if __name__ == "__main__":
    unittest.main()
