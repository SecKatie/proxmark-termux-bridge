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

No pty, no mount namespaces, no permissions anywhere in the path. Works
from a Termux shell directly, or from inside a proot-distro container
(loopback is shared).

## Components

| Path                   | What it is                                              |
|------------------------|---------------------------------------------------------|
| `src/pm3-bridge.c`     | the bridge daemon (single-file C, ~600 lines)          |
| `scripts/proxmark`     | one-shot session: bridge up, client runs, bridge down |
| `scripts/pm3-usb`      | start the bridge standalone                             |
| `scripts/pm3-usb-stop` | stop a standalone bridge                                |

## Install

The bridge is dependency-free (libc only); you just need a C compiler:

```bash
pkg install clang make    # or gcc
make
make install              # -> $PREFIX/bin/{pm3-bridge,pm3-usb,pm3-usb-stop,proxmark}
```

You also need a pm3 client — this repo does not build one. Any client that
supports a `tcp:` transport works. For Termux, the upstream guide covers
installing the package and building the client from source:

<https://github.com/RfidResearchGroup/proxmark3/blob/master/doc/termux_notes.md>

Make sure the client matches your device firmware: a mismatched client
refuses to connect and reports the version discrepancy. Building the client
from the commit reported by `hw version` (per the upstream guide) avoids
this.

## Usage

```bash
proxmark                        # interactive session (bridge auto-managed)
proxmark -c "hw version"        # single command
proxmark -s myscript.cmd        # command scripts
```

`proxmark` starts the bridge, runs the client, and stops the bridge when
the client exits — including on Ctrl+C or when the terminal goes away.
(Arguments are passed through to the client.)

For manual control (e.g. sharing one bridge between two clients):

```bash
pm3-usb                         # bridge stays up
proxmark3 -p tcp:127.0.0.1:51935   # any TCP-capable pm3 client
pm3-usb-stop
```

Bridge state lives in `~/.pm3-bridge/` (`log`, `pid`, `ready`).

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

## License

MIT — see [LICENSE](LICENSE).