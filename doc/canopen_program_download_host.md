# CANopen firmware download: host-side implementation spec

This spec is for implementing the **host (master) side** of firmware download over
CANopen, in a Flutter/Dart app. The device side already exists and has been tested
on hardware. It is a Zephyr RTOS node running CANopenNode v4 with MCUboot, and it
implements the CiA 302-3 program download objects.

The reference host implementation is Zephyr's west runner,
`zephyr/scripts/west_commands/runners/canopen_program.py` (Python, using the
`canopen` library). It has been run successfully against this device: download,
test boot, confirm and rollback all work. Your Dart implementation should follow
the same sequence (section 5).

---

## 1. Target device facts

| Item | Value |
|---|---|
| CAN | Classic CAN (not FD), 11-bit standard IDs, **125 kbit/s** |
| Node ID | **10** by default (`CONFIG_CANOPEN_NODE_ID`). Make it configurable, range 1–127. |
| Bootloader | MCUboot, swap-using-offset mode (supports test boot and automatic rollback) |
| Image to send | `zephyr.signed.bin` (MCUboot-signed binary). Never `zephyr.bin` or `.hex`. |
| Max image size | Slot size is 0xF6000 (1,007,616 bytes) on FRDM-MCXN947, minus the MCUboot trailer. Reject files above ~1,000,000 bytes. |
| Typical image | ~86 KB; takes **~43 s** at 125 kbit/s (measured) |
| SDO | Expedited and **segmented** transfers only. **Block transfer is NOT enabled** on the device: do not implement or use it. |
| SDO server timeout | **1000 ms**. If the device receives no frame for 1 s mid-transfer, it aborts the transfer. |
| Other nodes | The bus may have other CANopen nodes (a node 32 was seen). Always address node 10 explicitly and never use NMT broadcast (node 0). |

---

## 2. CAN transport (platform dependent)

Put all CAN I/O behind an interface, so the CANopen logic is pure Dart and testable:

```dart
class CanFrame { final int id; final Uint8List data; /* len 0..8 */ }
abstract class CanTransport {
  Future<void> open({required int bitrate});
  Future<void> send(CanFrame f);
  Stream<CanFrame> get frames;   // all received frames
  Future<void> close();
}
```

**Ask the user which platform(s) the app targets before picking a transport.** Options:

| Platform | How |
|---|---|
| Android (USB OTG), Windows, Linux, macOS | Drive the USB-CAN adapter directly with the **gs_usb (candleLight) USB protocol** over libusb or the Android USB host API. The user's adapter is an **Innomaker USB2CAN**, USB VID:PID **1d50:606f**, which is gs_usb/candleLight compatible. |
| Linux desktop (alternative) | SocketCAN (`can0`) via `dart:ffi` (`socket(PF_CAN, SOCK_RAW, CAN_RAW)`). The interface must first be brought up with `ip link set can0 up type can bitrate 125000`. |
| iOS | No USB host access. It needs a gateway, e.g. a BLE or Wi-Fi to CAN bridge. Out of scope unless the user asks. |

### gs_usb protocol notes (verify against Linux `drivers/net/can/usb/gs_usb.c`)
- Vendor control requests, `wIndex` = interface 0, `wValue` = channel 0, little-endian payloads:
  - `bRequest 0` HOST_FORMAT: send `u32 0x0000BEEF` (bmRequestType 0x41).
  - `bRequest 4` BT_CONST (read, 0xC1): device clock (48 MHz on this adapter) and timing limits.
  - `bRequest 1` BITTIMING: `{u32 prop_seg, phase_seg1, phase_seg2, sjw, brp}`.
    For **125 kbit/s at 48 MHz: brp=24, prop_seg=6, phase_seg1=7, phase_seg2=2, sjw=1**
    (16 time quanta, sample point 87.5%; matches what Linux chose for this adapter).
  - `bRequest 2` MODE: `{u32 mode, u32 flags}`, with mode 1 = start and 0 = reset. Use flags 0 (no hardware timestamps).
- Bulk frames (classic CAN, no timestamp) are 20 bytes:
  `u32 echo_id, u32 can_id, u8 can_dlc, u8 channel, u8 flags, u8 reserved, u8 data[8]`.
  - **Received** frames have `echo_id == 0xFFFFFFFF`.
  - **TX** frames: set your own `echo_id` (0..N). The device echoes each one back when it has been sent. Ignore echoes, or use them for flow control.
  - `can_id` bit 29 (`0x20000000`) marks an error frame; bit 31 = extended ID, bit 30 = RTR.
- Bulk endpoints: IN 0x81, OUT 0x02 on candleLight firmware. Read them from the descriptors rather than hard-coding.
- This adapter's firmware does **not** support automatic bus-off restart. On bus-off, stop and restart the channel (MODE reset, then start).

---

## 3. CANopen frames needed

COB-IDs for node `N` (default 10):

| Purpose | COB-ID | Direction |
|---|---|---|
| NMT command | `0x000` | host → node: `[cmd, N]` |
| SDO request | `0x600 + N` (`0x60A`) | host → node |
| SDO response | `0x580 + N` (`0x58A`) | node → host |
| Boot-up / heartbeat | `0x700 + N` (`0x70A`) | node → host: 1 byte |

- **NMT `cmd` byte:** `0x01` start (operational), `0x02` stop, `0x80` **enter pre-operational**, `0x81` reset node, `0x82` reset communication.
- **Byte from `0x70A`:**
  - `0x00` is the **boot-up message**, sent once after every reset.
  - Heartbeat states: `0x7F` pre-operational, `0x05` operational, `0x04` stopped.
  - The node was seen sending heartbeats about once a second, but **don't depend on heartbeats**. Use the boot-up message and SDO responses.

### SDO client (CiA 301): all multi-byte fields little-endian
Request and response frames are always 8 bytes (pad with zeros). `idx` = 16-bit index, `sub` = 8-bit sub-index.

**Upload (read), expedited.** All objects you read here are 1 or 4 bytes.
- Request: `[0x40, idx_lo, idx_hi, sub, 0,0,0,0]`
- Response: `[0x4F|0x4B|0x47|0x43, idx_lo, idx_hi, sub, d0..d3]` (1, 2, 3 or 4 valid bytes, LE).
  Also accept `0x42` (expedited, size not indicated → 4 bytes). Treat `0x41` (a segmented upload would be needed) as an error for these objects.

**Download (write), expedited, ≤4 bytes** (used for 1F51):
- Request: `[0x2F, idx_lo, idx_hi, sub, value, 0,0,0]` (1 byte; use 0x2B, 0x27, 0x23 for 2, 3, 4 bytes)
- Response: `[0x60, idx_lo, idx_hi, sub, 0,0,0,0]`

**Download, segmented** (used for the image → 1F50:1):
1. Initiate with size indicated: `[0x21, idx_lo, idx_hi, sub, size(u32 LE)]` → expect `[0x60, idx_lo, idx_hi, sub, ...]`.
2. Segments, each carrying up to 7 data bytes in bytes 1..7:
   - `byte0 = (t << 4) | ((7 - n) << 1) | c`
   - `t` = toggle bit, **starts at 0** and alternates every segment.
   - `n` = number of data bytes in this segment (1..7).
   - `c` = 1 only on the **last** segment.
   - Expected response: `byte0 == 0x20 | (t << 4)`, i.e. `0x20` or `0x30`. A wrong toggle in the response is a protocol error: abort.
3. Strictly one segment in flight: send, wait for the response, then send the next. Do not pipeline.

**Abort (either direction):** `[0x80, idx_lo, idx_hi, sub, abort_code(u32 LE)]`.
- Any device response with byte0 `0x80` means the transfer failed. Report the abort code (section 7).
- To cancel your own transfer, send an abort with code `0x08000000`.

**Timeouts:**
- Wait up to **2 s** for each SDO response; the device may be busy erasing or writing flash.
- Never leave more than ~1 s between your frames in an active transfer (the device times out at 1 s).
- Don't retry individual segments. On any failure, abort and restart the whole procedure from step 4 of section 5.
- Only one SDO transfer to the node at a time.

---

## 4. Program download objects on the device

All are ARRAYs with sub-index 0 = 1. Use **sub-index 1** (program number 1).

| Object | Type / access | Meaning |
|---|---|---|
| `0x1F50:1` Program data | DOMAIN, write-only | The image is downloaded here, segmented |
| `0x1F51:1` Program control | U8, read/write | Write = command, read = status |
| `0x1F56:1` Program software ID | U32, read-only | Checksum of the image in flash (see the caveat below) |
| `0x1F57:1` Flash status | U32, read-only | Flash status and error code |

**0x1F51 commands (write) and status (read):**

| Value | Name | As a command | As a status |
|---|---|---|---|
| `0x00` | STOP | Allowed unless status is `0x80` | Stopped |
| `0x01` | START | Allowed unless status is `0x80`. If an image was downloaded: request an MCUboot test upgrade and **reset the node** (it reboots ~50 ms after the SDO response). Otherwise it only sets the status. | Running (normal after boot, once confirmed) |
| `0x02` | RESET | **Not supported** → abort `0x06090030` | – |
| `0x03` | CLEAR | Only allowed when status is STOP. Prepares slot1 and resets flash status. | Cleared, ready for data |
| `0x80` | CONFIRM (Zephyr specific) | Marks the running MCUboot image as permanent. A no-op (OK) if it's already confirmed. | **Running an unconfirmed test image.** Takes priority over every other status. While in this state, STOP and START are rejected with `0x08000022`. |

**Device rules (from the firmware source, `src/canopen_program.c`):**
- **Any write to 0x1F51 needs NMT pre-operational**, otherwise abort `0x08000022`. Writes must be exactly 1 byte, otherwise `0x06070010`.
- **Writing 0x1F50 needs status CLEAR**, otherwise abort `0x08000022` and 1F57 becomes `0x08`.
  - When the last segment arrives: status → STOP, and 1F57 → `0x00` (or `0x06` if the byte count didn't match).
  - During a download: 1F57 = `0x01`.
- **After a node reset, status starts as `0x01`, or `0x80` if the new image isn't confirmed.** Download state survives NMT "reset communication" but not "reset node".
- **An interrupted or aborted download leaves status CLEAR and 1F57 possibly at `0x01`.** Recover with STOP → CLEAR.
- **Hardware failures** return abort `0x06060000`, and the node also sends an EMCY message.

**0x1F57 flash status values:** `0x00` OK · `0x01` in progress · `0x02` no valid program · `0x04` data format unknown · `0x06` data format error / short download · `0x08` not cleared (CLEAR missing) · `0x0A` flash write error · `0x0C` address error · `0x0E` flash secured · `0x7E` unspecified.

**0x1F56 software ID caveat:**
- **Intended value:** CRC-32 (IEEE, the same as zlib `crc32`) of `file[0 : ih_img_size]` of the `.signed.bin`. Read `ih_img_size` as a `u32` at file offset 12.
- **Current firmware on FRDM-MCXN947:** the value is **not** a standard CRC-32, because the chip's hardware CRC driver chains chunks incorrectly. Also, the value read between download and START is wrong.
- **Until the firmware is fixed:** treat 1F56 as an **opaque ID**. Display it, and check that it **changes** after a successful update and is **non-zero**. Don't compare it with a locally computed CRC.
- **After a fix:** a local `crc32(file[0:ih_img_size])` should equal 1F56 read after reboot. Make this comparison a feature flag.

---

## 5. Download sequence (same as the west runner)

Input: node ID, the `.signed.bin` bytes, and options `confirm` (default true) and `confirmOnly` (default false).

0. **Validate the file:**
   - It has at least 32 bytes.
   - The magic `u32 LE` at offset 0 is `0x96F3B83D`.
   - `ih_hdr_size` (`u16` at offset 8) plus `ih_img_size` (`u32` at offset 12) ≤ file length.
   - The file is within the size limit.
   - Optionally show the image version from offset 20: `u8 major, u8 minor, u16 revision, u32 build`.
1. **Wait for flash status OK:** poll `1F57:1` until it reads 0, with a 10 s timeout. If it's still non-zero, warn and continue; the reference runner does the same, and an earlier aborted download leaves it at `0x01`.
2. **Read `1F56:1`** (old software ID) for display and later comparison.
3. **NMT enter pre-operational:** send `[0x80, N]` on COB-ID 0x000. Optionally confirm with a heartbeat of `0x7F`.
4. **Read `1F51:1`:**
   - If it's `0x80`, the node is running an unconfirmed image. Either confirm it first (write `0x80`; the reference runner's `confirmOnly` mode does exactly this), or stop and ask the user. Otherwise the next steps fail with `0x08000022`.
   - If `confirmOnly`: write `1F51:1 = 0x80` and finish.
5. **Write `1F51:1 = 0x00`** (STOP).
6. **Write `1F51:1 = 0x03`** (CLEAR).
7. **Poll `1F57:1` until it reads 0** (10 s timeout).
8. **Segmented download** of the **whole file** to `1F50:1`, with the total size indicated. Report progress as bytes acknowledged / total. Support cancellation by sending SDO abort `0x08000000`.
9. **Poll `1F57:1` until it reads 0** (10 s timeout). Any non-zero value is a failure: show its meaning.
10. **Optionally read `1F56:1`** (staged image ID; currently unreliable, see section 4).
11. **Write `1F51:1 = 0x01`** (START).
    - The node replies, then reboots into MCUboot, which swaps the images.
    - Start listening for boot-up **before** sending START.
    - If the START response times out but a boot-up message follows, treat START as successful.
12. **Wait for the boot-up message** `0x70A [0x00]`. MCUboot's swap takes a few seconds; use a 30 s timeout.
13. **Read `1F56:1`.** It should differ from step 2.
14. **If `confirm`:**
    1. Enter pre-operational (`[0x80, N]`).
    2. Write `1F51:1 = 0x80`.
    3. Read `1F51:1` and expect `0x01`.

    If you skip confirming, the new image runs only until the next reset; then MCUboot reverts to the previous image. Tested and working.
15. **Optionally put the node back to operational:** NMT `[0x01, N]`.

Expose progress as a stream of states (validating → preparing → erasing → downloading(pct) → verifying → starting → waitingBoot → confirming → done/failed) with human-readable error messages.

---

## 6. Suggested Dart structure
- `CanTransport` (section 2) plus implementations: gs_usb and/or SocketCAN, and **`MockCanTransport`**.
- `SdoClient`: `Future<Uint8List> upload(idx, sub)`, `Future<void> download(idx, sub, bytes, {onProgress, cancelToken})`. It picks expedited for ≤4 bytes and segmented otherwise. It throws `SdoAbortException(code)` and `SdoTimeoutException`.
- `NmtClient`: `send(cmd, node)`, `Future<void> waitBootUp(node, timeout)`.
- `McubootImage`: parses and validates the header; exposes version, sizes, and the local CRC.
- `ProgramDownloader`: the section 5 state machine, driven by the above.
- **Tests:** write a simulated device on top of `MockCanTransport` that implements the section 4 rules exactly, including the abort codes and the 1 s server timeout. Unit-test the happy path, an unconfirmed image, aborts, timeouts, wrong toggle, cancel mid-download, and recovery after an interrupted download.

---

## 7. SDO abort codes you may see

| Code | Meaning here |
|---|---|
| `0x05030000` | Toggle bit not alternated (a client bug) |
| `0x05040000` | SDO protocol timed out (you were too slow; >1 s between frames) |
| `0x05040001` | Invalid or unknown command specifier (a client bug) |
| `0x06010001` / `0x06010002` | Wrote a read-only object / read a write-only object |
| `0x06020000` | Object doesn't exist: firmware without program download support |
| `0x06060000` | Hardware error (flash or bootloader operation failed) |
| `0x06070010` | Wrong data length (e.g. 1F51 write not exactly 1 byte) |
| `0x06070012` / `0x06070013` | Data too long / too short (sent size ≠ indicated size) |
| `0x06090030` | Invalid value (unsupported 1F51 command, e.g. RESET 0x02) |
| `0x08000000` | General error (also what you send to cancel) |
| `0x08000022` | **Wrong device state:** not pre-operational, STOP/START while unconfirmed (`0x80`), CLEAR while not stopped, or data sent without CLEAR |

---

## 8. Acceptance tests on real hardware (all passed with the reference runner)
1. Read 1F51/1F56/1F57. Expect `0x01` or `0x80`, non-zero, and `0`.
2. Confirm-only on a freshly flashed board: `0x80` → `0x01`.
3. Full download of a modified image: the serial log shows the new build, 1F56 changed, 1F51 = `0x01`.
4. Download with `confirm = false`: 1F51 reads `0x80`. Press the board's reset button: MCUboot reverts, the previous image runs, and 1F51 = `0x01`.
5. Negative: write 1F51 while operational → `0x08000022`. Write 1F50 without CLEAR → `0x08000022` and 1F57 = `0x08`.
6. Cancel mid-download, then run the whole procedure again: it must succeed.

## 9. Open questions to ask the user before coding
- Which platforms: Android, Windows, Linux, macOS, iOS? This decides the transport.
- Always the Innomaker USB2CAN, or other adapters (PCAN, Kvaser, …) too?
- Should the bitrate and node ID be user-configurable, or fixed?
- Is a node scan wanted (listen for heartbeats or boot-ups to list node IDs)?
- Where do images come from: file picker, bundled asset, or download from a server?
