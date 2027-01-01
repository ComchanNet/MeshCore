"""Check the names, update manifests and guards of this fork's own releases."""
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import atalaya_release as release  # noqa: E402

RELEASES = "https://github.com/ComchanNet/MeshCore/releases"
TAG = "atalaya-v1.19.0.3"
NAME = "heltec_v4_companion_observer_mqtt"


class AtalayaReleaseTest(unittest.TestCase):
    def setUp(self):
        self.out = Path(self.empty())

    def empty(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        return temp.name

    def add(self, variant=NAME, version="v1.19.0.3", merged=True, partsig="1:2:9000:5000"):
        stem = "%s-%s-atalaya-9001d07" % (variant, version)
        (self.out / (stem + ".bin")).write_bytes(b"app")
        if merged:
            (self.out / (stem + "-merged.bin")).write_bytes(b"all")
        if partsig:
            (self.out / (variant + ".partsig")).write_text(partsig + "\n")

    def test_tag_is_version_and_build(self):
        self.assertEqual(release.parse_tag(TAG), ("v1.19.0", 3))
        for bad in ("atalaya-v1.19.0", "atalaya-v1.19.0.0", "v1.19.0.3", "atalaya-v1.19.0.3-rc1", "atalaya-v1.19.0.03"):
            with self.assertRaises(ValueError):
                release.parse_tag(bad)

    def test_manifest_points_at_the_file_of_its_own_release(self):
        self.add()
        release.manifests(self.out, RELEASES, TAG, [NAME])
        self.assertEqual(json.loads((self.out / (NAME + ".json")).read_text()), {
            "baseVersion": "v1.19.0", "build": 3, "version": "v1.19.0.3", "hash": "9001d07",
            "file": RELEASES + "/download/" + TAG + "/" + NAME + "-v1.19.0.3-atalaya-9001d07.bin",
            "partSig": "1:2:9000:5000",
        })
        release.checksums(self.out)
        listed = [line.split("  ")[1] for line in (self.out / "SHA256SUMS").read_text().splitlines()]
        self.assertEqual(listed, sorted(p.name for p in self.out.iterdir() if p.name != "SHA256SUMS"))

    def test_nothing_missing_or_extra_is_released(self):
        for broken, expected in ((dict(merged=False), NAME), (dict(partsig=None), NAME), (dict(version="v1.19.0.2"), NAME),
                                 (dict(variant="other"), NAME), (dict(variant="x" * 120), "x" * 120),
                                 (dict(partsig="1" * 256), NAME)):
            with self.subTest(broken), tempfile.TemporaryDirectory() as temp:
                self.out = Path(temp)
                self.add(**broken)
                with self.assertRaises(ValueError):
                    release.manifests(self.out, RELEASES, TAG, [expected])
        self.out = Path(self.empty())
        with self.assertRaises(ValueError):
            release.manifests(self.out, RELEASES, TAG, [NAME])

    def test_channels_never_lead_to_a_build_without_the_edge(self):
        env = release.build_env(RELEASES, "v1.19.0", 3)
        for name in ("OTA_MANIFEST_BASE_URL", "OTA_MANIFEST_BASE_STABLE_URL", "OTA_MANIFEST_BASE_DEV_URL"):
            self.assertTrue(env[name].startswith(RELEASES))
        poll = (release.ROOT / "scripts/poll-ota-variants.txt").read_text().split()
        self.assertFalse(set(release.variants()) & set(poll))

    def test_a_new_device_publishes_nowhere(self):
        for name in release.variants():
            files = [p.read_text() for p in release.ROOT.glob("variants/*/platformio.ini")]
            section = next(t.split("[env:%s]\n" % name)[1].split("\n[")[0] for t in files if "[env:%s]\n" % name in t)
            # Upstream's own defaults are a broker in each of these two.
            for slot in (1, 2):
                self.assertIn("\n  -D MQTT_DEFAULT_SLOT%d_PRESET='\"none\"'\n" % slot, section)

    def test_a_release_runs_every_unit_test(self):
        text = (release.ROOT / ".github/workflows/release-atalaya-firmware.yml").read_text()
        sections = re.findall(r"^\[env:(native\w*)\]\n(.*?)(?=^\[|\Z)", (release.ROOT / "platformio.ini").read_text(), re.M | re.S)
        suites = {name for name, body in sections if "test_framework" in body}
        self.assertIn("native_webconfig_login", suites)
        self.assertEqual(set(re.findall(r"-e (\S+)", re.search(r"pio test .*", text)[0])), suites)
        self.assertIn("run: node test/test_webconfig_login/browser.js webui/index.html\n", text)


if __name__ == "__main__":
    unittest.main()
