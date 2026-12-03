# AS608 template transfer proof-of-concept guide

This guide covers the bench sketch in
[`esp32/template_transfer_poc/`](../esp32/template_transfer_poc/template_transfer_poc.ino)
that proves a fingerprint template enrolled on one AS608-family module can be
moved to another module and still match the same finger. Use it before
deploying the [fingerprint template sync feature](./TEMPLATE_SYNC.md) and to
validate every newly purchased sensor module.

## Why this matters

AS608 templates are a proprietary minutiae format. They transfer reliably only
between modules running the same firmware family; boards sold as "AS608" are
often R307/R308/ZFM variants with incompatible formats. The transfer mechanism
itself uses two protocol commands:

| Command | Code | Purpose |
|---------|------|---------|
| `UpChar` | `0x08` | Upload the template in a char buffer to the host |
| `DownChar` | `0x09` | Download a template from the host into a char buffer |

## Verified results (2026-12-01)

On the project's modules (handshake reports capacity 300, packet size 128):

- Templates are **768 bytes** (not the classic 512). Never hardcode 512; size
  buffers from the actual `UpChar` payload length.
- The **`DownChar` acknowledgement is intermittent**: the module sometimes
  stays completely silent and simply waits for the data stream. Treat the ack
  as optional and rely on the subsequent `Store` acknowledgement.
- A template enrolled on module A, transferred through the ESP32, stored on
  module B, matched the same finger at **score 179** (scores above 100 are
  comfortable; 20–60 is marginal). Multi-finger repeats also passed.

## Wiring

Two-module mode (`TWO_MODULES 1`, default):

| Signal | ESP32 pin |
|--------|-----------|
| Module A TX | GPIO16 (same as the production scanner wiring) |
| Module A RX | GPIO17 |
| Module B TX | GPIO25 |
| Module B RX | GPIO26 |

Both modules share 3.3V and GND with the ESP32.

Single-module mode (`TWO_MODULES 0`): wire one module to GPIO16/17. Enroll and
upload with module A attached, power down, swap in module B, and continue. The
template survives in ESP32 RAM only while the board is not reset.

## Serial console commands (115200 baud)

| Key | Action |
|-----|--------|
| `a` / `b` | Handshake module A / B; prints capacity and packet size |
| `e` | Enroll on A (two captures + `RegModel`; nothing stored to A's flash) |
| `u` | `UpChar`: A's char buffer → ESP32 RAM; prints length and first bytes |
| `d` | `DownChar`: RAM → B, then `Store` into slot 1 |
| `v` | Capture on B and `Search`; prints `PoC PASS` on a slot-1 match |
| `c` | Template counts on both modules |
| `x` / `X` | Delete slot 1 on B / empty module B's database |

## Validating a new module batch

1. Build and upload the PoC sketch (it is self-contained; no libraries).
2. Run `e` → `u` → `d` → `v` with the same finger.
3. Check that `u` reports the same template length as the existing fleet
   (768 bytes) and that `v` matches with a healthy score.
4. Repeat with two or three different fingers (`X` to wipe between runs).

A module that reports a different template length or never matches belongs to
a different firmware family and must not be mixed into the fleet.

## Failure interpretation

- `module sent 0 bytes` debug line — power, GND, or swapped TX/RX wiring.
- Garbage bytes in the debug trace — baud mismatch or electrical noise.
- `DownChar ack: none` — expected quirk; the sketch continues automatically.
- `Store` fails — the module rejected the data stream; compare packet sizes
  from both handshake banners (the sketch sends 128-byte data packets).
- `v` reports `not found in library` repeatedly — template formats are not
  interchangeable between the two modules.
