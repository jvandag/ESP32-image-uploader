# ESP32 animal image uploader

A Svelte 5 / Vite web app hosted directly on an ESP32 using LittleFS. Choose an animal photo, crop a square, choose JPEG (compressed on the phone or computer, decoded by the FPGA in hardware), 16-bit RGB565 or 24-bit RGB888, and submit it to an external FPGA CPU over SPI. No ESP32 display, WebSockets, cloud service, or image decoder on the ESP32 is required.

Two boards are configured in `platformio.ini`:

| Environment | Board | Flash / PSRAM | Partitions | SPI pins (CS, MOSI, SCLK, MISO) |
| --- | --- | --- | --- | --- |
| `adafruit_feather_esp32_v2` (**default**) | Adafruit Feather ESP32 V2 | 8 MB / 2 MB | `partitions.csv` | 33, 19, 5, 21 |
| `esp32s3_n16r8` | ESP32-S3-WROOM-1 N16R8, the FPGA project's board | 16 MB / 8 MB octal | `partitions_16MB.csv` | 10, 11, 12, 13 |

`default_envs` keeps a plain `pio run` / **Upload** on the Feather. Select the S3 explicitly, either with `-e esp32s3_n16r8` (or `--environment esp32s3_n16r8` for the scripts), or in VS Code with the status-bar environment picker or the `esp32s3_n16r8` sidebar tasks. Don't copy the S3's GPIO10–13 mapping onto a classic ESP32, where GPIO6–11 are flash pins.

## Image flow

1. Choose a JPEG, PNG, WebP, AVIF, or BMP that the browser can decode. Both source dimensions must be at least 320 pixels; the starting ratio is unrestricted. Input is capped at 30 MiB and 40 megapixels. HEIC is not supported.
2. Select bird, cat, dog, or horse as the expected class. This is a user-provided label, not browser-side animal detection. The FPGA performs classification.
3. Adjust the square crop's size and horizontal/vertical position. The crop never selects less than 320×320 source pixels. Preview it, or return to adjust the crop.
4. Choose the upload format: **JPEG** (default, with a quality slider, default 95), **Raw 16-bit** (RGB565) or **Raw 24-bit** (RGB888). The browser resizes the selected area to exactly 320×320 and converts or compresses it before uploading; the preview shows exactly what is sent (for JPEG, the file itself as the browser decodes it). Transparency is composited onto white. The page keeps JPEG selected when the FPGA is busy or unavailable. Firmware without a JPEG capability field, such as the standalone CNN, starts on Raw 16-bit.
   JPEG files come from the page's own encoder (`web/src/jpeg.js`), not `canvas.toBlob`: browsers choose the chroma subsampling themselves (4:4:4 at high quality in Chrome and Safari), while the FPGA decoder is built and verified for **baseline, YCbCr 4:2:0, no restart markers**, which this encoder always writes. A 320×320 photo at quality 95 is about 20–45 KB, against 200 KB for RGB565.
5. Submit sends one binary file in an HTTP multipart POST to `/api/image?format=jpeg|raw16|raw24&size=<bytes>&animal=<0..3>` (plus `quality=` for JPEG, and `depth=` for raw formats so older firmware keeps working). RGB565 is 204,800 bytes; RGB888 is 307,200 bytes; a JPEG is a complete .jpg file. The ESP32 buffers the complete image in PSRAM (falling back to heap), validates its size (and for JPEG, that the header is baseline 320×320 4:2:0 without restart markers), and forwards the bytes unchanged over SPI. Uploaded photos are never written to flash.
6. Success means the FPGA returned the expected byte count and matching CRC-32. Classification replies are printed to the ESP32 serial monitor; the web success message confirms delivery, not classification.
7. Timing: the page lists how long this device took to compress/convert the image, to upload it to the ESP32 (measured in the browser), the ESP32's receive time, and the ESP32 → FPGA time up to the receipt with the SPI share. The serial monitor prints the same per image:
   `[http] received 28033-byte JPEG (q95) from the browser in 38.6 ms (5.81 Mbit/s)` and
   `[fpga] JPEG sent: 14.2 ms to the FPGA receipt (SPI 2.9 ms, quad, display pass 2.8 ms), ESP32 total 53.0 ms`.

HTTP is sufficient for this request/response upload and works over the ESP32 access point or a shared Wi-Fi network. WebSockets would not inherently improve the image transfer rate; actual throughput depends on Wi-Fi and how quickly the FPGA drains its SPI FIFO.

Direct HTTP POST is selected by default on firmware that supports it. Clear **Use direct HTTP POST** to compare against multipart. Older firmware uses multipart automatically. The browser sends the same prepared bytes and labels the transfer mode next to the upload time. The direct route is `POST /api/image/direct`. It takes the file as the body with `Content-Type: image/jpeg` for JPEG or `application/octet-stream` for raw pixels, and reads the format and label from `X-Image-Format` and `X-Image-Animal`. `X-Jpeg-Quality` is optional and used for logging. The firmware advertises this option through `directUpload` in `/api/status`.


## Build and flash

Requires Node.js 22.12+ (or 20.19+) and PlatformIO. The project was built with Node 24 and Espressif32 platform 6.9.0 / Arduino-ESP32 2.0.17. The lockfile pins web dependencies.

From this repository in Bash (Git Bash on Windows):

Build just the website:

```bash
bash scripts/build-website.sh
```

Build the website and firmware, then program both onto the ESP32:

```bash
bash scripts/deploy-esp32.sh --port COM5
```

Replace `COM5` with the ESP32's port (for example `/dev/ttyUSB0` on Linux or `/dev/cu.usbserial-...` on macOS) and close any serial monitor first. Both scripts work regardless of the terminal's current directory when invoked by their full paths. They install the locked website dependencies by default; add `--skip-install` for faster rebuilds when dependencies have not changed. The deployment script finds PlatformIO on PATH or in the VS Code extension's usual user installation on Windows, macOS, or Linux. You can override it with `--platformio "/path/to/platformio"`, and choose a PlatformIO environment with `--environment`. It builds both images before flashing and stops on any failure.

For the ESP32-S3 N16R8, add the environment:

```bash
bash scripts/deploy-esp32.sh --environment esp32s3_n16r8 --port COM5
```

From **PowerShell** on Windows, run the script through Git Bash. Plain `bash` may be the WSL launcher, which can't see Windows' Node.js or PlatformIO:

```powershell
& "C:\Program Files\Git\bin\bash.exe" scripts/deploy-esp32.sh --environment esp32s3_n16r8 --port COM5
```

The manual commands below also work in PowerShell: use `npm.cmd`, and `pio` or `$env:USERPROFILE\.platformio\penv\Scripts\pio.exe`, with `-e esp32s3_n16r8` added to each `pio run`.

The equivalent manual commands are:

```bash
cd web
npm ci
npm run build
cd ..
pio run
pio run -t upload --upload-port COM5
pio run -t uploadfs --upload-port COM5
pio device monitor --port COM5 --baud 115200
```

Replace `COM5` with your ESP32's port. If `pio` is not on PATH, use the deployment script's automatic lookup, the PlatformIO VS Code terminal, or its Upload / Upload Filesystem Image tasks. Flash both the firmware and filesystem initially; rebuild and re-upload the filesystem after web changes. `npm run build` replaces the generated `data/` directory. The 8 MB partition table provides two 2 MB firmware slots and a 3.9375 MB LittleFS partition; it must be changed for boards with less flash.

The firmware requests 40 MHz (HT40) on 2.4 GHz in both router and hotspot mode. The peer and network conditions determine the actual channel width. The startup serial log reports whether the driver accepted the request.

With no configuration, join Wi-Fi **ESP32-Animal-Uploader**, password **animal320**, and open **http://192.168.4.1**. The application and assets work without an internet connection.

To use an existing network, copy `include/secrets.example.h` to `include/secrets.h`, fill in the SSID/password, and rebuild the firmware. On successful connection, use the IP printed in the serial monitor or `http://animal-uploader.local`. A connection failure after 15 seconds falls back to the access point. `secrets.h` is Git-ignored; change the example AP password for your deployment.

## SPI wiring

Defaults for the **Feather ESP32 V2 → Nexys A7 Pmod JB**:

| Signal | Feather GPIO | Pmod JB |
| --- | --- | --- |
| CS# | 33 | JB4 |
| MOSI | 19 | JB10 |
| SCLK | 5 | JB3 |
| MISO | 21 | JB9 |
| GND | GND | JB5 or JB11 |

Power each board through its own USB connection and share ground. Do not connect Pmod VCC to the ESP32. The ATTN wire is optional and unused: this firmware polls the status header and drains replies every 50 ms while idle.

For the **ESP32-S3 N16R8** (`esp32s3_n16r8` environment), the wiring is the FPGA project's existing Pmod JB wiring:

| Signal | ESP32-S3 GPIO | Pmod JB |
| --- | --- | --- |
| CS# | 10 | JB4 |
| MOSI | 11 | JB10 |
| SCLK | 12 | JB3 |
| MISO | 13 | JB9 |
| IO2 (quad, WP) | 14 | JB8 |
| IO3 (quad, HD) | 21 (9 preferred) | JB2 |
| GND | GND | JB5 or JB11 |

IO2/IO3 are only needed for quad writes (FPGA `wb_esp_spi` v2.0). GPIO9 is the S3's IO_MUX pin for HD. On GPIO21, which is the current wiring, ESP-IDF routes the whole SPI bus through the GPIO matrix. That works at 20 MHz but has a slower MISO input path. After moving the wire, set `-DFPGA_PIN_IO3=9`. Removing both IO lines from `platformio.ini` builds a single-line-only firmware.

Either USB port can flash the S3. The native USB port (Espressif VID 303A) sometimes needs BOOT + RST to enter download mode. The serial log (`Serial`, including the `[spi]` lines) comes out on the COM/UART port (CH343).

Pins and clock can be overridden using `-DFPGA_PIN_CS=...`, `-DFPGA_PIN_MOSI=...`, `-DFPGA_PIN_SCLK=...`, `-DFPGA_PIN_MISO=...`, `-DFPGA_PIN_IO2=...`, `-DFPGA_PIN_IO3=...` and `-DFPGA_SPI_HZ=...` in PlatformIO `build_flags`; the `esp32s3_n16r8` environment does exactly that (20 MHz, quad pins set). Defaults are SPI mode 0, MSB first, 10 MHz, no quad pins. Keep the FPGA link at or below 20 MHz (the receiver allows 25 MHz).

## Required FPGA update for 24-bit images

> **Status in the FPGA project:** this change is already merged into `sw/apps/test_mbwb_esp_image_freertos.c` on the `ddr2_integration` branch (2026-11-28). It was merged by hand, because that branch's receive loop had changed since `91f328b` and the patch no longer applies cleanly. With that branch, just rebuild the Vitis app `ddr2_test`; there's nothing to apply. The instructions below are for checkouts of the older `integration` branch.

The original FPGA receiver accepts **only 320×320 RGB565**. This repository includes [fpga/receiver-rgb888.patch](fpga/receiver-rgb888.patch), extending its MicroBlaze application to accept RGB565 and RGB888 while preserving the existing SPI transport and legacy 16-bit sender. No RTL/bitstream change is needed for the extension.

The patch targets the `integration` branch of [CaseyRasor/ECE544_Final_Project](https://github.com/CaseyRasor/ECE544_Final_Project/tree/integration), inspected at commit `91f328bb201fb393c0c53f965999362a8e8d897e`. From a checkout of that repository:

```powershell
git apply --check "D:/Git Repos/ESP32-image-uploader/fpga/receiver-rgb888.patch"
git apply "D:/Git Repos/ESP32-image-uploader/fpga/receiver-rgb888.patch"
```

Then **rebuild and run the `esp_screen_CNN` MicroBlaze application in Vitis** using its existing BSP and drivers. Its `src/UserConfig.cmake` compiles `sw/apps/test_mbwb_esp_image_freertos.c`, which is the file this patch changes. Follow the upstream build instructions for the platform and FPGA setup. If later upstream changes prevent application, regenerate against the chosen checkout with `python scripts/make-receiver-patch.py path/to/ECE544_Final_Project` and review the result; the generator rejects unexpected source changes.

The patched receiver reads 640-byte RGB565 rows or 960-byte RGB888 rows, computes the CRC over the original received bytes, and feeds full RGB888 precision to the existing 5×5 averaging stage for the 64×64 CNN input. Its existing FPGA-side LCD output still uses RGB565; only that display copy is quantized. The ESP32 firmware has no display dependency.

Without this update, **16-bit uploads still work**. A 24-bit submission to the old receiver is rejected before its IMAGE mailbox or pixel bytes are sent, with an explanation in the web interface.

## Wire protocol

Each full-duplex SPI transaction retains the upstream eight-byte header:

| Bytes | ESP32 → FPGA | FPGA → ESP32 |
| --- | --- | --- |
| 0 | Command: poll `0`, WRITE `1`, READ `2`, MAILBOX `4` | Sync `0xA5` |
| 1 | Reserved `0` | Flags; upper nibble = protocol version 1 |
| 2–3 | Reserved `0` | RX_FREE, big-endian |
| 4–5 | Mailbox bits 31–16 | TX_AVAIL, big-endian |
| 6–7 | Mailbox bits 15–0 | USER, big-endian |
| 8 onward | WRITE payload | READ payload |

The IMAGE mailbox is `0x02IILLDD`: `II` is a wrapping image index, `LL` is the expected class (bird=0, cat=1, dog=2, horse=3), and `DD` selects the format. The sender uses `DD=0` for original-compatible RGB565, `DD=24` (decimal, `0x18`) for RGB888 and `DD=0x4A` (`'J'`) for JPEG. The patched receiver also accepts explicit `DD=16` (`0x10`).

USER bit `0x0001` is READY, `0x0004` means ready for IMAGE pixel data, the capability bit `0x0008` advertises RGB888 support, `0x0010` invites quad writes (the FPGA app sets it while SW6 is down), and `0x0020` advertises the hardware JPEG decoder (wb_esp_spi v2.2). The ESP32 sends a JPEG only when `0x0020` is set. The ESP32 waits for the IMAGE bit after sending the mailbox. It respects RX_FREE and never writes more than 4,080 payload bytes per transaction (one DMA descriptor including the header). Since header values are captured before the transaction's payload, bytes just sent are subtracted from the cached free-space count.

**Image payload.** `SpiLink::sendPixels` streams the image in chunks. While one chunk is on the wire (polled transfer, no interrupt), the next is copied from PSRAM into a second DMA buffer. Those two buffers are separate from the status-poll buffer: when they were shared, every poll between chunks zeroed 8 bytes of a prepared quad chunk. A status poll runs only when the known free space drops below 512 bytes, and it never sleeps. The old loop's `delay(1)` and per-chunk copy had cut the link to 11 Mbit/s once the FPGA emptied its FIFO faster than the link filled it. With quad pins configured and the `0x0010` bit set, each chunk is a **quad write**: command `0x81` on MOSI, then the payload on MOSI/MISO/IO2/IO3 (high nibble first, IO3 = bit 7), half duplex, with no header. The FPGA releases MISO for it. Quad and single-line use two SPI devices on one bus, so CS (GPIO10) is driven by software. Measured on the FPGA: 66.6 Mbit/s quad (24.6 ms per RGB565 image), 19.3 Mbit/s single-line (84.9 ms). The serial log prints `[spi] <bytes> in <ms> (<Mbit/s>), quad|single-line, <writes> writes, <polls> polls` per image.

Both pixel formats are row-major, top-left first. RGB565 is high byte first; RGB888 is R, G, B with no alpha, padding, or file header. A JPEG is sent as the stream `"JPEG"` + the file length (u32, little endian) + the .jpg file + 0–3 zero bytes to a multiple of 4; the FPGA app reads the 8-byte header and hands the file to the hardware decoder, which feeds the CNN directly. The receiver replies `IMAGE <index> <bytes> bytes crc32=<hex>` (count and CRC-32 of the whole stream), followed by its existing `CLASS ...` output. A JPEG receipt may end in ` show`: the FPGA wants the same stream once more to put the decoded image on its LCD (the first pass goes only to the CNN, at full speed). It sets `0x0004` again when ready, the ESP32 resends, and the FPGA replies `SHOW <index> <bytes> bytes crc32=<hex>`. Stalled transfers and missing receipts produce HTTP errors, and CRC mismatches never report success. Reset the FPGA after a failed partial SPI transfer if it does not recover.

## What the linked test programs actually do

The linked [`esp_screen_CNN`](https://github.com/CaseyRasor/ECE544_Final_Project/tree/integration/esp_screen_CNN) is **the FPGA's MicroBlaze application**, not ESP32 firmware. Its configured [image application](https://github.com/CaseyRasor/ECE544_Final_Project/blob/91f328bb201fb393c0c53f965999362a8e8d897e/sw/apps/test_mbwb_esp_image_freertos.c) receives images over SPI, streams rows to an ST7796S LCD, averages 320×320 down to 64×64, runs MobileNet CNN inference, measures timings, displays class/scores/PASS-or-FAIL, holds results for three seconds, and returns CRC and classification text.

The ESP32 code is in [`PlatformIO/ESP32_bridge`](https://github.com/CaseyRasor/ECE544_Final_Project/tree/integration/PlatformIO/ESP32_bridge). It sends embedded test photos selected over the serial console; it also provides console echo, status, clock, mailbox, bulk-throughput, and CRC test commands. At the inspected commit it does not receive images over Wi-Fi. This project supplies that missing web upload path.

The Svelte/Vite + LittleFS structure follows [jvandag/ESP32-Web-App-Test](https://github.com/jvandag/ESP32-Web-App-Test), inspected at `5e7b57cc09da7978f3ad870b29e41f8a7cfd9dad`, with the ESP32 display, LEDs, and WebSockets omitted.

## Reading the source

The source includes detailed comments explaining the implementation and its assumptions. A useful reading order is:

1. `web/src/App.svelte`: UI state, asynchronous file loading, square-crop controls, preview preparation, HTTP upload, and status/error handling. Svelte `$state`, `$derived`, and `$effect` connect the controls to the processing functions.
2. `web/src/image.js`: source-pixel crop geometry, canvas resizing, alpha composition, RGB565 packing, RGB888 packing, JPEG preparation, and reconstructing the selected precision for preview.
   `web/src/jpeg.js`: the baseline 4:2:0 JPEG encoder (color conversion, chroma averaging, DCT, IJG quality scaling, Annex K Huffman tables) and a header inspector.
3. `src/main.cpp`: Arduino startup, Wi-Fi/AP selection, LittleFS asset serving, multipart upload events, bounded RAM ownership, and forwarding only complete frames.
4. `include/SpiLink.h` and `src/SpiLink.cpp`: local SPI setup, the eight-byte header, conservative FIFO accounting, capability negotiation, mailbox announcement, payload chunks, and CRC-verified receipts.
5. `scripts/build-website.sh` and `scripts/deploy-esp32.sh`: Bash argument parsing, dependency installation, PlatformIO discovery, build order, and uploading firmware plus website files. The deployment script currently defaults to `COM10`; `--port` overrides it.
6. `scripts/make-receiver-patch.py`: checked text replacements that extend the upstream MicroBlaze receiver. Comments inside its generated C additions also appear in `fpga/receiver-rgb888.patch`.
7. `web/test/`, `web/browser-tests/`, and `test/host/`: geometry/byte tests, real-browser flows with mocked HTTP, and the simulated FPGA peer used to exercise the production SPI implementation.

Configuration comments explain `platformio.ini`, `partitions.csv`, the Wi-Fi example header, Vite/Svelte settings, and Playwright projects. `web/src/app.css` is expanded into readable rules with comments covering layout, controls, focus, crop overlays, and mobile behavior.

`web/package.json` is strict JSON, which does not allow comments. Its `scripts` run Vite (`dev`, `build`, `preview`), Svelte diagnostics (`check`), Node's pure-image tests (`test`), and Playwright's browser tests (`test:browser`). Its development dependencies supply Svelte, the Vite/Svelte compiler integration, diagnostics, and browser testing; the finished ESP32 serves only built assets. `web/package-lock.json` records the exact dependency tree and integrity values for `npm ci`. Keep that generated lockfile, built `data/` assets, and `.pio/` artifacts machine-managed rather than adding inline explanatory text to them.

## Development and validation

```powershell
Set-Location web
$env:VITE_DEVICE_URL = 'http://192.168.4.1'
npm.cmd run dev
```

Vite proxies `/api` to that device address. Use the computer's network IP to open the dev UI on a phone connected to the same network. Cropping and preview work with no ESP32 connected; Submit requires the device.

```powershell
# From web/:
npm.cmd run check
npm.cmd test
npm.cmd run test:browser
npm.cmd run build
# From the repository root:
pio run
pio run -t buildfs
powershell.exe -NoProfile -ExecutionPolicy Bypass -File scripts/test-spi.ps1
```

The browser tests use installed Microsoft Edge and exercise desktop and mobile layouts with a mocked HTTP endpoint. The native SPI tests require Visual Studio C++ Build Tools and compile the production SPI implementation against a fake FPGA peer. The tests cover both raw depths, JPEG framing and display-pass receipts, legacy compatibility, FIFO backpressure, CRC mismatch, missing replies, bad sync, and receiver stalls. These checks do not replace physical ESP32/FPGA testing. The receiver patch was checked against the upstream source; a Vitis build and end-to-end hardware verification are still required.
