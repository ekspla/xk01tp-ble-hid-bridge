# ble-hid-usb-bridge

A **transparent BLE-HID → USB-HID bridge** for a bare-metal nRF52840 USB dongle.

The dongle connects to a Bluetooth Low Energy keyboard/mouse as a BLE **central**,
subscribes to its HID-over-GATT reports, and re-presents them to the host as a
**plain USB HID device**. To the PC it looks like an ordinary wired
keyboard/mouse — no driver, no OS Bluetooth stack, works in the BIOS/boot menu.
This is the same idea as a Logitech Bolt/Unifying receiver, but built on an
off-the-shelf Nordic dongle and firmware you can read and modify.

> **Scope today:** the firmware is tuned for and tested with the
> [roBa](https://github.com/kumamuk-git/roBa) split keyboard (a ZMK trackball
> keyboard). It mirrors roBa's exact HID report map, so it currently works
> cleanly with devices that share that report layout. Making it adapt to *any*
> BLE keyboard/mouse is on the [roadmap](#roadmap), not done yet. The keyboard
> itself runs **unmodified** stock ZMK — all the work is in the dongle.

## Why a dongle?

A BLE keyboard can already talk to a PC directly. A transparent receiver dongle
still buys you things direct BLE doesn't:

- **No pairing UI / driver.** The PC sees a USB HID device. Works at the BIOS
  prompt, on a KVM, on a machine where you can't pair Bluetooth.
- **Deterministic low latency.** The dongle is always the central and pins the
  link to its own fast parameters instead of leaving it to the host's
  power-saving Bluetooth stack (see [Latency](#latency-tuning)).
- **One familiar object** you move between machines.

## Hardware

| | |
| --- | --- |
| Dongle | **Raytac MDBT50Q-CX-40** (nRF52840, USB-C, 1 MB flash) |
| Bootloader | Nordic Open Bootloader (SDFU), pre-flashed |
| SDK | nRF Connect SDK (NCS) **v2.9.3** / Zephyr |

Two non-obvious things about this specific dongle, both handled in
[`firmware/boards/`](firmware/boards/):

- **`REGOUT0` must be set to 3.0 V.** On USB (high-voltage) power the GPIO
  output defaults to 1.8 V, which is too low to drive the LEDs. The board init
  hook writes `REGOUT0 = 3.0 V` in UICR and resets once. Use the
  `raytac_mdbt50q_cx_40_dongle` board, **not** the generic `nrf52840dongle`
  board — the generic one boots but the LEDs stay dark.
- **Non-standard bootloader layout.** The CX-40's SDFU bootloader sits high in
  flash, so the settings/NVS partition has to be placed deliberately to avoid
  overlapping it (otherwise `bt_enable()` deadlocks with `EDEADLK` because NVS
  has no erased sector). See [`firmware/m1-hogp/pm_static.yml`](firmware/m1-hogp/pm_static.yml).

## How it works

```
 roBa (ZMK, BLE peripheral)                 nRF52840 dongle                    PC
 ┌───────────────────────┐   BLE HID    ┌───────────────────────────┐  USB HID ┌─────┐
 │ keyboard / mouse /     │ ───────────▶│ BLE central (bt_hogp)      │ ────────▶│ HID │
 │ consumer reports       │  (HoGP)     │  → USB HID device          │ (1 ms)   │ dev │
 └───────────────────────┘             │  transparent report forward│          └─────┘
                                        └───────────────────────────┘
```

- Scans for the HID service (UUID `0x1812`), connects, pairs (Just Works + LESC),
  bonds, discovers HIDS, and subscribes to every input report.
- The USB HID report descriptor is roBa's exact report map (keyboard report 1,
  consumer report 2, mouse report 3). Incoming BLE reports are forwarded to the
  matching USB endpoint **byte-for-byte**.
- A small serialized queue prevents duplicate/dropped reports, and a mouse delta
  accumulator means motion is never lost even if a USB write momentarily stalls.

### Latency tuning

The dongle deliberately holds an aggressive, gaming-grade link instead of
letting the connection drift to a power-saving profile:

- **7.5 ms connection interval**, slave latency 0 (`min = max = 6`).
- **2M PHY** to halve air time per report.
- **1 ms USB polling** on the device side.
- Zephyr's automatic adoption of the peripheral's preferred parameters
  (`BT_GAP_AUTO_UPDATE_CONN_PARAMS`) is disabled, and slow parameter-update
  requests from the keyboard are rejected, so the fast link is *held*, not just
  requested once.

In practice this is indistinguishable from — or better than — a direct BLE
connection to the same keyboard.

## Features

- Transparent keyboard + mouse + consumer (media) forwarding.
- **Pairing mode + bonded-peer lock.** Once bonded, the dongle is made
  *non-bondable*, so it sticks to its one paired keyboard and quietly ignores
  other BLE HID devices. No address matching, no fragile heuristics.
- **Bond-clear button.** Hold the dongle button **3 s** to erase all bonds and
  re-enter pairing mode (LED fast-blink).
- **LED status:** solid = connected, slow blink = looking for the bonded
  keyboard, fast blink = pairing mode.

## Limitations (read these)

- **Caps Lock / Num Lock LED is not forwarded.** roBa's HID descriptor is
  input-only — it exposes no LED output report — so there is nothing on the
  keyboard to forward the host's LED state to. Dropped by design.
- **Re-pairing needs both sides cleared.** Like any BLE receiver, to re-pair you
  must clear the bond on *both* the dongle (3 s button) *and* the keyboard
  (ZMK `&bt BT_CLR`). Clearing only one side fails with a key-mismatch /
  authentication error — this is normal BLE bonding, not a bug.
- **No MITM protection.** The dongle has no display and no usable input, so
  pairing is unauthenticated "Just Works" (with LE Secure Connections crypto).
  An active man-in-the-middle at pairing time is not defended against; passive
  eavesdropping of the pairing is (ECDH). This is an inherent limit of a
  screenless/keyless receiver.
- **Single device, fixed descriptor.** The USB descriptor is roBa's report map,
  baked in at build time. A keyboard with a *different* report layout will pair
  but its reports won't line up. See [Roadmap](#roadmap).

## Build

Requires nRF Connect SDK **v2.9.3** and its toolchain (install via nRF Connect
for Desktop → Toolchain Manager, or the VS Code extension).

```sh
# from the SDK workspace (e.g. c:\ncs\v2.9.3), pointing -s/-d at this repo
west build -b raytac_mdbt50q_cx_40_dongle/nrf52840 \
           -s <repo>/firmware/m1-hogp \
           -d build -p always \
           -- -DBOARD_ROOT=<repo>/firmware
```

- `-DBOARD_ROOT=<repo>/firmware` makes the backported CX-40 board visible.
- On Windows, build into a **short path** (e.g. `C:\b\...`) to stay under
  `MAX_PATH` — the out-of-tree board root makes object paths long.
- Add `-Dm1-hogp_CONFIG_ROBA_DBG=y` for a verbose CDC-console debug build;
  omit it for the quiet production build.

## Flash (DFU)

The dongle ships with Nordic's Open Bootloader, so flashing is over USB serial —
no debugger needed.

```sh
# 1. package the app as a DFU zip
nrfutil nrf5sdk-tools pkg generate --hw-version 52 --sd-req 0x00 \
        --application build/m1-hogp/zephyr/zephyr.hex \
        --application-version 1 app.zip

# 2. enter the bootloader: hold the button while plugging the dongle in
#    (it enumerates as "nRF52 SDFU USB", VID 0x1915)

# 3. flash
nrfutil nrf5sdk-tools dfu usb-serial -pkg app.zip -p <COM>
```

DFU only rewrites the application region, so **bonds survive a re-flash**. After
flashing, unplug and re-insert normally (no button) to run the app.

### First-time deadlock note

If you are flashing onto a dongle whose settings partition still contains
garbage from a different layout, `bt_enable()` can deadlock. The one-shot
[`firmware/m1-erase/`](firmware/m1-erase/) app erases just the settings region;
flash it once, then flash `m1-hogp`.

## Roadmap

Making this a **universal** receiver (any BLE keyboard/mouse, not just roBa) runs
into a three-way trade-off — you can have at most two of:

- **T** — byte-exact transparency (no parsing, full fidelity)
- **F** — a fixed, stable USB descriptor (no re-enumeration when you switch devices)
- **A** — arbitrary input device support

| Pick | Drop | Approach |
| --- | --- | --- |
| T + F | A | **today** — hard-code one device's descriptor |
| T + A | F | read the connected device's report map, mirror it as the USB descriptor, re-enumerate on change |
| F + A | T | normalize/remap any input onto a fixed canonical descriptor (this is what [hid-remapper](https://github.com/jfedor2/hid-remapper) does) |

The planned next step (`M2`) is the **T + A** path: persist the paired device's
report map and present a matching USB descriptor, re-enumerating when you pair a
new device.

## Prior art

There is plenty of adjacent work, but the specific combination here — *finger-
sized, bare-metal MCU, transparent, driverless USB HID, low-latency* — is
sparsely covered:

- [**jfedor2/hid-remapper**](https://github.com/jfedor2/hid-remapper) — closest
  on nRF52840; driverless USB HID, but a *remapper* (parses and re-emits) rather
  than a pure transparent mirror.
- [**quaxalber/bluetooth_2_usb**](https://github.com/quaxalber/bluetooth_2_usb) —
  closest in function (any BT keyboard/mouse → USB HID, BIOS-capable), but needs
  a full Raspberry Pi + Linux + BlueZ, not a thumb-sized MCU dongle.
- **ZMK dongle mode** — driverless USB HID and low latency, but requires the
  keyboard to *be* a ZMK device rebuilt as a peripheral; not transparent.

## Licensing

Multi-licensed; each file's `SPDX-License-Identifier` header is authoritative.
The bridge firmware (`firmware/m1-hogp/`) is derived from Nordic's `central_hids`
sample and is therefore **`LicenseRef-Nordic-5-Clause`** — usable only on Nordic
SoCs (fine here, it's an nRF52840). Board support is `Apache-2.0`. See
[`LICENSE`](LICENSE) and [`NOTICE`](NOTICE) for the full picture.

## Acknowledgements

- Nordic Semiconductor — nRF Connect SDK and the `central_hids` sample this is
  built on.
- The Zephyr Project — RTOS and the CX-40 board support.
- [kumamuk-git/roBa](https://github.com/kumamuk-git/roBa) — the keyboard this
  bridge was built for.
