# Patched bluetoothd for the PC host

The stock Debian bluez 5.82 `bluetoothd` on the PC has three problems that
hurt pi-keyboard over bt-zero. These patches fix all of them. The patched
binary is deployed at `/usr/libexec/bluetooth/bluetoothd` on the PC
(original kept aside — restore from the `bluez_5.82-1.1_amd64.deb` if needed).

## What the patches do

| Patch | File | Fix |
|---|---|---|
| `pk-device.patch` | `src/device.c` | Drop `NFY_MULTI` from GATT client features → peer servers send plain `0x1b` notifications instead of batching into `0x23` PDUs (kills the 10 ms `NFY_MULT_TIMEOUT` latency and sidesteps hog-lib's missing `0x23` demux) |
| `pk-gatt-client.patch` | `src/shared/gatt-client.c` | Same for the `write_client_features` path that ORs the bit back in |
| `pk-hog-lib.patch` | `profiles/input/hog-lib.c` | Backport of three upstream fixes: input queue until the uHID exists (von Dentz 2022), register/demux `0x23` Handle Multiple Value Notification (Pusaka 2021), retry x3 on transient `0x0E` GATT errors during attach (issue #1911) |

## Why CSF matters

`cli_feat_write_cb` in the peer's `gatt-database.c` *accumulates* CSF bits
(`state->cli_feat[0] |= value`) in memory. Once a client has ever written
`NFY_MULTI`, the server keeps batching notifications for that client until
the *server's* bluetoothd restarts — even if later writes don't contain the
bit. If `0x23` PDUs reappear in `btmon`, restart bluetoothd **on the Zero**
(`sudo systemctl restart bluetooth pkbt`) — the in-memory state clears.

## Rebuild / deploy

```sh
apt source bluez            # or use bluez-src/bluez_5.82-1.1.dsc
dpkg-source -x bluez_5.82-1.1.dsc bluez-5.82
cd bluez-5.82
patch -p1 < /path/to/repo/pc/bluez/pk-device.patch
patch -p1 < /path/to/repo/pc/bluez/pk-gatt-client.patch
patch -p1 < /path/to/repo/pc/bluez/pk-hog-lib.patch
./configure --enable-library --disable-udev ...   # match debian flags
make -j$(nproc)
scp src/bluetoothd <pc>:/tmp/
ssh <pc> 'sudo systemctl stop bluetooth &&
          sudo cp /tmp/bluetoothd /usr/libexec/bluetooth/bluetoothd &&
          sudo systemctl start bluetooth'
```

The build tree used last time lives at `~/bluez-src/bluez-5.82` on the dev
machine (in-tree `make`, binary at `src/bluetoothd`).

## Verification

```sh
sudo btmon | grep -E "0x1b|0x23|Connection interval"
# expect: Handle Value Notification (0x1b) only, interval 7.50 msec
```

## Known leftovers

- **Dead first attach** (see `docs/incidents/0005-hogp-dead-first-attach.md`): hog's attach still
  stalls intermittently — a gatt request never completes, `gatt_op` stays
  non-empty, `read_report_map` never fires. Healed by pk-agent in ~2 s.
- One observed SEGV in `attrib_callbacks_remove` during teardown — possibly
  related to the `GATTRIB_ALL_HANDLES` `0x23` registration. Seen once.
- A `-d` debug drop-in may still be installed on the PC
  (`/etc/systemd/system/bluetooth.service.d/`); remove when done debugging.
