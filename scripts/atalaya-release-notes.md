MeshCore companion observer firmware for the Heltec V4 that can be an [Atalaya](https://github.com/ComchanNet/atalaya-ce) edge itself, with no computer next to it.

**Before you install:** your Atalaya server must speak protocol 7. An older one refuses the device.

- **Your device already runs a companion observer:** flash the file without `merged`, as in [Installing it](https://github.com/@REPOSITORY@/blob/@TAG@/docs/atalaya_edge.md#installing-it). Settings, contacts and identity stay.
- **A first install:** flash the `merged` file at `0x0`. It erases some of the settings kept on the device, the Atalaya address and key among them.
- **Your device runs an earlier release from here:** press **Update now** on its page in Atalaya, or type `ota update` on the device.

Then set the server's address and the edge's key: see [Setting it up](https://github.com/@REPOSITORY@/blob/@TAG@/docs/atalaya_edge.md#setting-it-up). The edge is off until you turn it on.
