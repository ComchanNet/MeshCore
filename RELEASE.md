# Releasing Firmware

GitHub Actions is set up to automatically build and release firmware.

It will automatically build firmware when one of the following tag formats are pushed.

- `companion-v1.0.0`
- `repeater-v1.0.0`
- `room-server-v1.0.0`

> NOTE: replace `v1.0.0` with the version you want to release as.

- You can push one, or more tags on the same commit, and they will all build separately.
- Once the firmware has been built, a new (draft) GitHub Release will be created.
- You will need to update the release notes, and publish it.

## Atalaya edge firmware (this fork)

The companion observer with the [Atalaya edge](docs/atalaya_edge.md) is released from this fork's GitHub releases. The
variants are in `scripts/atalaya-variants.txt`.

1. Tag the commit `atalaya-v1.19.0.1`: MeshCore's version, then a build number that goes up with every release. Push the
   tag. The version must be the one in `examples/companion_radio/MyMesh.h`.
2. `release-atalaya-firmware.yml` runs the tests, builds, and makes a **draft** release. Nobody sees it yet.
3. Try the files of the draft on a device, edit the notes, and publish it.
   - Published as the latest release, it is offered to every device on `ota check`, and on its page in Atalaya within six hours.
   - Published as a pre-release, it is only for those who download it.

Release the Atalaya server first when the firmware speaks a newer protocol than the released server: that one refuses it.

Do not change the files of a published release, and do not delete the latest one: devices read their update from it. To
take a bad release back, publish a new one with a higher build number.

`python3 scripts/atalaya_release.py atalaya-v1.19.0.1` makes the same files in `out/` on your computer.

Do not name a branch of this fork `observer-firmware` or `observer-firmware-dev`: a push to them starts the observer
project's own release.
