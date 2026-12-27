# SOVS helper

Firmware for an **ESP32-S3-DevKitC-1 N16R8** that sits permanently beside the
OVMS module (LilyGo T-Call A7670E V1.0 on the rev B motherboard) and flashes it
through the module's ROM serial bootloader — the same thing esptool or the
macOS app's "Flash modul" does over USB, but without a Mac and a cable.

The module is 4 MB, factory-only, with the app partition ~98 % full, so OVMS
cannot do OTA itself. The helper keeps a complete module image in its own
16 MB flash and writes it into the module on request:

- **From a phone**: join the helper's Wi-Fi, open `http://192.168.4.1/`,
  upload `ovms3.bin` (and optionally `bootloader.bin` / `partitions.bin`) from
  the GitHub release, press *Flash module*.
- **Over cellular** (needs the OVMS side, not written yet): OVMS downloads the
  release and streams it to the helper over the UART link below, then asks it
  to flash.

Nothing in `ovms/` is changed. The helper is a separate ESP-IDF project.

## Wiring

| T-Call A7670E V1.0 | Header pin | Helper (S3) | What |
| --- | --- | --- | --- |
| VBUS (5 V) | P1 pin 19 | 5V | power |
| GND | P2 pin 1 | GND | ground |
| U0RXD | P2 pin 5 | GPIO17 | helper TX → module |
| U0TXD | P2 pin 4 | GPIO18 | module → helper RX |
| RST/EN | P1 pin 2 | GPIO4 | reset (open drain) |
| IO0 | P2 pin 14 | GPIO5 | bootloader mode (open drain) |
| IO32 | | GPIO15 | link: helper TX → OVMS (optional) |
| IO33 | | GPIO16 | link: OVMS TX → helper, also wakes it (optional) |

- The T-Call's USB-UART chip stays on the same lines behind 470 Ω resistors.
  The helper only drives the lines while flashing and leaves them high
  impedance otherwise, so **USB flashing from the Mac keeps working**.
- EN and IO0 have 10 kΩ pull-ups on the T-Call; the helper only pulls them low.
- IO32/IO33 are free on the rev B motherboard (checked in its schematic).
- **Do not plug USB into the helper while it is powered from the module's
  5 V** — the two supplies would be joined. For bench work, power it from USB
  only and leave 5V unconnected.
- In the car: remove the DevKitC's power LED (it draws current all the time).

## Over USB instead of the wires

For the bench, one USB cable replaces the wires: the S3 is the USB host, the
module is the device. The helper looks for a USB serial chip for 2 s at the
start of every job and uses the wires when there is none. Supported are the
T-Call's CH9102 (and other CDC-ACM chips), CP210x and CH340/341.
**Not tested on hardware yet.**

1. Flash the helper over **COM** (below) and note the Wi-Fi password from the
   console. Then unplug COM from the computer.
2. Power the module from the motherboard (12 V).
3. Connect the S3's **USB** port (not COM) to the T-Call's USB-C port, not its
   Micro-USB port (that is the modem). USB-C to USB-C needs no adapter.
4. The T-Call's USB-C and VBUS pin are the same line, so the module's 5 V goes
   through the cable and should power the S3. Leave the S3's 5V pin
   unconnected, and never connect a computer at the same time.
5. On the web page, press *Check connection* first: it reads the chip and the
   flash size and restarts the module, and writes nothing. Then upload and
   *Flash module*.

On most boards the S3's USB port does not supply 5 V itself. A module that is not on the
motherboard needs an OTG adapter with its own power input.

## Build and flash the helper

GitHub Actions builds it on every push to `helper/` (workflow *Helper build*,
ESP-IDF 5.5); the binaries are the run's `sovs-helper` artifact.

First flash, over the board's **COM** USB port, e.g. with
[esptool-js](https://espressif.github.io/esptool-js/) in Chrome:

| File | Offset |
| --- | --- |
| `bootloader.bin` | 0x0 |
| `partitions.bin` | 0x8000 |
| `ota_data_initial.bin` | 0xf000 |
| `sovs-helper.bin` | 0x20000 |

Or locally with ESP-IDF ≥ 5.5: `idf.py set-target esp32s3 && idf.py flash monitor`.
The console (115200 baud on COM) shows the Wi-Fi name and password at boot.
`platformio.ini` is there for PlatformIO, but untested.

Later updates of the helper itself: `POST /api/helper/update` with
`sovs-helper.bin` (a build that does not start is rolled back).

## Behaviour

- After power-on or a press on **RST** (or **BOOT** while it is awake): Wi-Fi access point
  `SOVS-helper-XXXX` (WPA2, random password stored in the helper, printed on
  the console) for 10 minutes, longer while a phone is connected.
- Otherwise it is in deep sleep. A frame from OVMS on the link wakes it.
- Flashing: checks the stored image (SHA-256), connects to the module,
  checks that the app matches the partition table (the uploaded one, or the
  one already in the module) and fits, writes bootloader / partition table /
  app — whichever are stored — and each is MD5-verified by the module. On
  failure the whole image is tried once more. Afterwards it restarts the
  module and keeps its first 8 s of console output (`/api/bootlog`).
- A normal update is **app only** (keeps all config), exactly like the Mac.

## HTTP API (Wi-Fi)

| Method | Path | |
| --- | --- | --- |
| GET | `/` | upload + flash page |
| GET | `/api/status` | JSON (below) |
| GET | `/api/bootlog` | module output after the last flash |
| PUT | `/api/part/{bootloader,partitions,app}` | body = file; query `offset=0x10000` (default per part), `sha256=<hex>` (checked if given), `version=<tag>` |
| DELETE | `/api/parts` | forget the stored image |
| POST | `/api/flash` | flash the module (async; poll status) |
| POST | `/api/check` | connect and restart the module, writes nothing (async; poll status) |
| POST | `/api/reset` | restart the module normally |
| POST | `/api/helper/update` | body = helper firmware |

Status:

```json
{"helper":"…","state":"idle|busy|done|failed","percent":0,"message":"…",
 "flash_size":4194304,
 "parts":{"bootloader":null,"partitions":null,
          "app":{"offset":65536,"size":3008176,"sha256":"…","version":"v1.2.0"}}}
```

## UART link to OVMS

460800 baud 8N1, helper GPIO16 = RX (from T-Call IO33), GPIO15 = TX (to IO32).

Frame (both directions):

```
A5 5A | type u8 | len u16 LE | payload[len] | crc16 LE
```

CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) over type, len and payload.
Payload ≤ 4104 bytes. Every command gets one reply with `type | 0x80`; the
first payload byte of a reply is a status: 0 ok, 1 busy, 2 bad request,
3 SHA-256 mismatch, 4 wrong offset, 5 error. Integers are little endian.

| Cmd | Payload | Reply after status |
| --- | --- | --- |
| 0x01 PING | – | status JSON (as `/api/status`) |
| 0x02 WIFI | minutes u16 (0 = 10) | `ssid\0password\0` |
| 0x10 BEGIN | part u8 (0 bootloader, 1 partitions, 2 app), offset u32, size u32, sha256[32], version (rest) | resume offset u32 |
| 0x11 DATA | offset u32, data (≤ 4096) | bytes received u32 |
| 0x12 END | – | – (status 3 if the SHA-256 does not match) |
| 0x20 FLASH | – | – (then poll PING) |
| 0x21 RESET | – | – |
| 0x22 CLEAR | – | – |
| 0x30 SLEEP | – | – (sleeps right after) |

- The helper may be asleep: send PING every ~200 ms until it answers (the
  first bytes wake it and are lost).
- **Resume**: a BEGIN for the same part, offset, size and SHA-256 as an
  unfinished upload returns how much it already has; continue DATA from there.
  A DATA at the wrong offset is answered with status 4 and the right offset.
- Writing a part invalidates the stored copy until END has verified it, so a
  half-received image is never flashed.
