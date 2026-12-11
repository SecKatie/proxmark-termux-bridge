# proxmark-termux-bridge

Use a [Proxmark3](https://github.com/RfidResearchGroup/proxmark3) with
**Android + Termux — without root**.

## The problem

Plug a Proxmark3 into an Android phone over USB OTG and the kernel handles
it fine: `cdc_acm` binds and creates `/dev/ttyACM0`. But Android creates
that node as `root:root` mode `0600`, and Termux runs unprivileged — the
device node can never be opened. The pm3 client only speaks termios-serial
/ Bluetooth / TCP, so it has no way through Android's `UsbManager` API
either.

## The solution

`termux-usb` can hand a USB device to a program as an open **usbfs file
descriptor**, and usbfs ioctls work without root. `pm3-bridge` takes that
fd, claims the Proxmark3's CDC interface (detaching `cdc_acm`), and pumps
its bulk endpoints over synchronous `USBDEVFS_BULK` ioctls into a TCP server
on `127.0.0.1`. Any pm3 client with a `tcp:` transport (or a plain TCP
connection) can then connect:

```
Proxmark3 <--USB--> termux-usb fd --> pm3-bridge --> 127.0.0.1:51935 --> pm3 client
```

No root, pseudo-terminal, or container is needed. Android still has to
approve USB access. Run the bridge in Termux; the client can run there or
inside a `proot-distro` container that shares loopback.

## Components

| Path                   | What it is                                              |
|------------------------|---------------------------------------------------------|
| `src/pm3-bridge.c`     | the bridge daemon                                    |
| `scripts/proxmark`     | one-shot session: bridge up, client runs, bridge down |
| `scripts/pm3-usb`      | start the bridge standalone                             |
| `scripts/pm3-usb-stop` | stop a standalone bridge                                |

## Install

Install the [Termux:API app](https://github.com/termux/termux-api#installation)
from the same source as your Termux app (for example, both from F-Droid).
Then run in Termux:

```sh
pkg install clang make git termux-api
git clone https://github.com/SecKatie/proxmark-termux-bridge.git
cd proxmark-termux-bridge
make
make install
```

The `termux-api` package provides `termux-usb`. If setup fails, connect the
Proxmark3 over USB OTG and check that `termux-usb -l` lists the device.

### Proxmark3 client

The client is installed separately and needs to support `tcp:` connections.
The upstream Termux guide covers both [installing the packaged client](https://github.com/RfidResearchGroup/proxmark3/blob/master/doc/termux_notes.md#install-proxmark3-package-which-follows-tagged-releases)
and [building the client from source](https://github.com/RfidResearchGroup/proxmark3/blob/master/doc/termux_notes.md#optional-building-proxmark3-client-from-source).
If the client reports a capability or firmware-version mismatch, use a client
built from the same release or commit as your device firmware.

## Usage

```bash
proxmark                        # interactive session (bridge auto-managed)
proxmark -c "hw version"        # single command
proxmark -s myscript.cmd        # command scripts
```

`proxmark` starts the bridge, runs the client, and stops the bridge when
the client exits — including on Ctrl+C or when the terminal goes away.
(Arguments are passed through to the client.)

For manual control, or to run the client from a separate shell or container:

```bash
pm3-usb                         # bridge stays up
proxmark3 -p tcp:127.0.0.1:51935   # any TCP-capable pm3 client
pm3-usb-stop
```

The bridge accepts one client at a time; clients can reconnect without
restarting it. The listener is loopback-only but has no authentication, so
other local apps or processes that can reach the port can connect. Stop the
bridge when you are done.

Bridge state lives in `~/.pm3-bridge/` (`log`, `pid`, `ready`). If startup
fails after USB permission is granted, check `~/.pm3-bridge/log`.
Set `PM3_BRIDGE_PORT` to override `51935`, or `PM3_BRIDGE_DIR` to change the
state directory. When using a custom directory, use it for both start and
stop.

## Notes & limitations

- The first `termux-usb` invocation may show Android's USB permission
  dialog; grant it once.
- The bridge is a daemon inside Termux: if Android reaps the app in the
  background it dies with it. `termux-wake-lock` before a long session
  helps. After unplugging/replugging, just start it again.
- Exactly one USB device may be attached (the wrapper picks the only one
  `termux-usb -l` lists).
- Tested on aarch64 Android (kernel 6.12 GKI) with a PM5 (AT32F437)
  running Iceman firmware; the bridge itself is device-agnostic CDC-ACM.

## Development

Run `make test` on Termux or Linux. The tests cover USB descriptor parsing
and TCP session cleanup with simulated USB errors; no Proxmark3 is needed.

## License

MIT — see [LICENSE](LICENSE).