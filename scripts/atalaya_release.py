#!/usr/bin/env python3
"""Builds a release of the companion observer firmware with the Atalaya edge, for this fork's GitHub releases.

    python3 scripts/atalaya_release.py atalaya-v1.19.0.1

The tag names the version: MeshCore's own (v1.19.0), then this fork's build number (1), which must go up
with every release. A device compares it with its own to know whether there is an update.

It builds every variant in scripts/atalaya-variants.txt and leaves in out/ what the release needs:

    <variant>-<version>-atalaya-<commit>.bin          for a device that has the firmware already
    <variant>-<version>-atalaya-<commit>-merged.bin   for a first install, over USB
    <variant>.json                                    what a device reads to find its update
    SHA256SUMS

Devices ask <releases>/latest/download/<variant>.json. GitHub answers with the file of the newest release
that is neither a draft nor a pre-release, so publishing the release is what offers the update.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
TAG_RE = re.compile(r"^atalaya-(v\d+\.\d+\.\d+)\.([1-9]\d*)$")
# The same names as in the observer project's flasher: letters only between version and commit.
ASSET_RE = re.compile(r"^(?P<variant>.+)-(?P<version>v\d+\.\d+\.\d+\.\d+)-atalaya-(?P<commit>[0-9a-f]{7,40})\.bin$")
# Sizes of the buffers a device copies these into (ESP32ManifestOTA.cpp), with the closing zero.
MAX_URL, MAX_PARTSIG = 200, 256


def parse_tag(tag):
    m = TAG_RE.match(tag)
    if not m:
        raise ValueError("%r is not a release tag like atalaya-v1.19.0.1" % tag)
    return m.group(1), int(m.group(2))


def source_version(root=ROOT):
    text = (root / "examples/companion_radio/MyMesh.h").read_text()
    return re.search(r'#define FIRMWARE_VERSION "([^"]+)"', text).group(1)


def variants(root=ROOT):
    return (root / "scripts/atalaya-variants.txt").read_text().split()


def build_env(releases, base, build):
    """What build.sh takes from the environment. Every channel but `poll`, which these builds do not have,
    stays with this fork: the observer project's builds would take the edge away."""
    return {
        "FIRMWARE_VERSION": base,
        "FIRMWARE_BUILD_NUMBER": str(build),
        "OTA_CHANNEL_TAG": "atalaya",
        "FILENAME_CHANNEL_TAG": "-atalaya",
        "OTA_MANIFEST_BASE_URL": releases + "/latest/download",
        "OTA_MANIFEST_BASE_STABLE_URL": releases + "/latest/download",
        "OTA_MANIFEST_BASE_DEV_URL": releases + "/download/atalaya-beta",
        "OTA_MANIFEST_BASE_POLL_URL": "https://observer.gessaman.com/poll/v",
        "PLATFORMIO_BUILD_FLAGS": (os.environ.get("PLATFORMIO_BUILD_FLAGS", "") + " -DOTA_HTTPS_REDIRECTS=1").strip(),
    }


def manifests(out, releases, tag, expected):
    """Writes <variant>.json for each firmware in `out`. Fails unless exactly the expected ones are there."""
    base, build = parse_tag(tag)
    done = set()
    for path in sorted(out.glob("*.bin")):
        if path.name.endswith("-merged.bin"):
            continue
        m = ASSET_RE.match(path.name)
        if not m or m["version"] != "%s.%d" % (base, build) or m["variant"] in done:
            raise ValueError("unexpected firmware file %s" % path.name)
        merged = path.with_name(path.stem + "-merged.bin")
        partsig = out / (m["variant"] + ".partsig")
        for needed in (merged, partsig):
            if not needed.is_file() or not needed.stat().st_size:
                raise ValueError("%s is missing" % needed.name)
        url = "%s/download/%s/%s" % (releases, tag, path.name)
        signature = partsig.read_text().strip()
        if len(url) >= MAX_URL or len(signature) >= MAX_PARTSIG:
            raise ValueError("%s: too long for a device to read" % m["variant"])
        manifest = {"baseVersion": base, "build": build, "version": m["version"], "hash": m["commit"],
                    "file": url, "partSig": signature}
        (out / (m["variant"] + ".json")).write_text(json.dumps(manifest, indent=2) + "\n")
        partsig.unlink()
        done.add(m["variant"])
    if done != set(expected):
        raise ValueError("built %s, expected %s" % (sorted(done), sorted(expected)))


def checksums(out):
    files = sorted(p for p in out.iterdir() if p.is_file() and p.name != "SHA256SUMS")
    lines = ["%s  %s\n" % (hashlib.sha256(p.read_bytes()).hexdigest(), p.name) for p in files]
    (out / "SHA256SUMS").write_text("".join(lines))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("tag")
    ap.add_argument("--repository", default=os.environ.get("GITHUB_REPOSITORY", "ComchanNet/MeshCore"))
    args = ap.parse_args()
    try:
        base, build = parse_tag(args.tag)
    except ValueError as err:
        ap.error(str(err))
    if base != source_version():
        ap.error("the tag says %s, the firmware is %s" % (base, source_version()))
    releases = "https://github.com/%s/releases" % args.repository
    env = {**os.environ, **build_env(releases, base, build)}
    names = variants()
    subprocess.run(["bash", "build.sh", "build-firmware", *names], cwd=ROOT, env=env, check=True)
    subprocess.run([sys.executable, "scripts/verify_ota_channel.py", "--expect", "prod"], cwd=ROOT, env=env, check=True)
    manifests(ROOT / "out", releases, args.tag, names)
    checksums(ROOT / "out")


if __name__ == "__main__":
    main()
