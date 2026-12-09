# ESP32 animal image uploader

A Svelte 5 / Vite web app hosted directly on an ESP32 using LittleFS. Choose an animal photo, crop a square, select 16-bit RGB565 or 24-bit RGB888, and submit it to an external FPGA CPU over SPI. The same page also runs from a Cloudflare relay (see *Cloudflare deployment*). Through it, a phone sends photos or live video to the FPGA, and anyone can watch the FPGA's OV5640 camera, which the FPGA JPEG-encodes in hardware. The ESP32 has no display and decodes no images.

Two boards are configured in `platformio.ini`:

| Environment | Board | Flash / PSRAM | Partitions | SPI pins (CS, MOSI, SCLK, MISO) |
| --- | --- | --- | --- | --- |
| `adafruit_feather_esp32_v2` (**default**) | Adafruit Feather ESP32 V2 | 8 MB / 2 MB | `partitions.csv` | 33, 19, 5, 21 |
| `esp32s3_n16r8` | ESP32-S3-WROOM-1 N16R8, the FPGA project's board | 16 MB / 8 MB octal | `partitions_16MB.csv` | 10, 11, 12, 13 |
| `esp32s3_idf` (**used for the FPGA demo**) | same S3, Arduino-ESP32 2.0.17 built as an ESP-IDF 4.4.7 component | same | same | same |
| `esp32s3_readbench` | same S3, FPGA → ESP32 read-throughput test build | same | same | same |

**`esp32s3_idf`** exists so `sdkconfig.defaults` can set lwIP: a 32 KB TCP receive window and a **32 KB send buffer** (the prebuilt SDK has 5,760 bytes, which held cloud video to ~125 KB/s). Keep the send buffer at 32 KB: at 16 KB each ~9 KB camera frame waited ~200 ms for a delayed ACK and the camera stream fell from ~26 to ~5 fps. Its `Serial` is on the S3's native USB port (`ARDUINO_USB_CDC_ON_BOOT=1`, TX timeout 1 ms: a 0 ms timeout makes Arduino 2.0.17's `HWCDC::write()` block until a host reads the port). esptool 4.8.1 resets the board into download mode over that port, so `pio run -e esp32s3_idf -t upload` needs no BOOT/RESET buttons. It needs `intelhex` in PlatformIO's Python.

`default_envs` keeps a plain `pio run` / **Upload** on the Feather. Select the S3 explicitly, either with `-e esp32s3_n16r8` (or `--environment esp32s3_n16r8` for the scripts), or in VS Code with the status-bar environment picker or the `esp32s3_n16r8` sidebar tasks. Don't copy the S3's GPIO10–13 mapping onto a classic ESP32, where GPIO6–11 are flash pins.

## JPEG uploads

After confirming the crop, enable **JPEG compression** and select a quality from 1% to 100%. The default is 95%. The browser uses a locally bundled MozJPEG WebAssembly encoder to produce a 320 x 320, 8-bit baseline sequential JPEG with 4:2:0 chroma subsampling and standard quality scaling. The ESP32 requires a receiver advertising JPEG support (`USER & 0x0020`), such as the final project's `final_application` MicroBlaze app.

JPEG uses `POST /api/image?format=jpeg&bytes=<count>&animal=<id>` with the compressed file in the usual multipart `image` field. The ESP32 sends mailbox `0x02IILL4A`, the ASCII magic `JPEG`, a little-endian 32-bit length, the JPEG file, and zero padding to a four-byte boundary. The CRC and receipt count cover the entire stream. The FPGA hardware decoder supplies the CNN downscaler and LCD frame from that single transfer. The FPGA reports a normal `IMAGE` receipt after validation and decode, or `JPEG ERROR <index>` on rejection. Both raw formats retain their existing API and SPI framing.

Direct uploads use `POST /api/image/direct` with a fixed `Content-Length`, `X-Image-Animal: 0..3`, and `X-Image-Format: jpeg|raw16|raw24`. Set `Content-Type` to `image/jpeg` for JPEG or `application/octet-stream` for raw pixels.

The page shows browser-to-FPGA elapsed time and SPI payload time after a successful receipt. At 115200 baud, the ESP32's `[upload]` log reports HTTP file receive time, SPI payload time, SPI delivery through the FPGA reply, and total time from HTTP file receive start through the reply. SPI delivery includes readiness, verification and, for JPEG, FPGA-side decode and resize. The original `[spi]` line reports payload throughput.

## Image flow

1. In **Picture mode**, choose **Take a picture** to open the device camera over HTTPS or localhost, or **Upload an image** to select a JPEG, PNG, WebP, AVIF, or BMP that the browser can decode. Both source dimensions must be at least 320 pixels. Input is capped at 30 MiB and 40 megapixels. HEIC is not supported. Picture and Video modes default to JPEG at 95% quality. Turn off **JPEG compression** to send raw pixels.
2. Select bird, cat, dog, or horse as the expected class. This is a user-provided label, not browser-side animal detection. The FPGA performs classification.
3. Adjust the square crop's size and horizontal/vertical position. The crop never selects less than 320×320 source pixels. Preview it, or return to adjust the crop.
4. Use the two-position slider to choose 16 or 24 bits **per pixel**. The browser resizes the selected area to exactly 320×320 and converts the pixels before uploading. The preview shows the selected upload precision. Transparency is composited onto white.
5. Submit sends one binary file in an HTTP multipart POST. RGB565 is 204,800 bytes; RGB888 is 307,200 bytes. These are raw pixels, not JPEG/PNG files or Base64. The ESP32 buffers the complete image in PSRAM (falling back to heap), validates its size, and forwards the bytes unchanged over SPI. Uploaded photos are never written to flash.
6. Success means the FPGA returned the expected byte count and matching CRC-32. The web UI also shows the FPGA's prediction for the last submitted photo. Video mode updates the prediction with each acknowledged frame. The upload response uses `classification: null` when a prediction is unavailable.

HTTP is sufficient for this request/response upload and works over the ESP32 access point or a shared Wi-Fi network. WebSockets would not inherently improve the image transfer rate; actual throughput depends on Wi-Fi and how quickly the FPGA drains its SPI FIFO.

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

For the **ESP32-S3 N16R8** (`esp32s3_n16r8` / `esp32s3_idf`), the wiring is the FPGA project's. The ESP32 moved from Pmod JB to **Pmod JD** on 2026-12-04 with the same pin numbers:

| Signal | ESP32-S3 GPIO | Pmod JD |
| --- | --- | --- |
| CS# | 10 | JD4 |
| MOSI | 11 | JD10 |
| SCLK | 12 | JD3 |
| MISO | 13 | JD9 |
| IO2 (quad, WP) | 14 | JD8 |
| IO3 (quad, HD) | 21 (9 preferred) | JD2 |
| GND | GND | JD5 or JD11 |

IO2/IO3 are only needed for quad writes (FPGA `wb_esp_spi` v2.0). GPIO9 is the S3's IO_MUX pin for HD. On GPIO21, which is the current wiring, ESP-IDF routes the whole SPI bus through the GPIO matrix. That works at 20 MHz but has a slower MISO input path. After moving the wire, set `-DFPGA_PIN_IO3=9`. Removing both IO lines from `platformio.ini` builds a single-line-only firmware.

Either USB port can flash the S3. The native USB port (Espressif VID 303A) sometimes needs BOOT + RST to enter download mode. With `esp32s3_n16r8` the serial log (`Serial`, including the `[spi]` lines) comes out on the COM/UART port (CH343); with `esp32s3_idf` it is on the native USB port.

Pins and clock can be overridden using `-DFPGA_PIN_CS=...`, `-DFPGA_PIN_MOSI=...`, `-DFPGA_PIN_SCLK=...`, `-DFPGA_PIN_MISO=...`, `-DFPGA_PIN_IO2=...`, `-DFPGA_PIN_IO3=...` and `-DFPGA_SPI_HZ=...` in PlatformIO `build_flags`; the `esp32s3_n16r8` environment does exactly that (20 MHz, quad pins set). Defaults are SPI mode 0, MSB first, 10 MHz, no quad pins. Keep the FPGA link at or below 20 MHz (the receiver allows 25 MHz).

## Required FPGA update for 24-bit images

> **Historical.** The FPGA project's `final_application` accepts RGB565, RGB888 and JPEG; nothing below needs applying. This change was first merged into `sw/apps/test_mbwb_esp_image_freertos.c` on the `ddr2_integration` branch (2026-11-28). It was merged by hand, because that branch's receive loop had changed since `91f328b` and the patch no longer applies cleanly. With that branch, just rebuild the Vitis app `ddr2_test`; there's nothing to apply. The instructions below are for checkouts of the older `integration` branch.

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

The IMAGE mailbox is `0x02IILLDD`: `II` is a wrapping image index, `LL` is the expected class (bird=0, cat=1, dog=2, horse=3), and `DD` selects the pixel depth. The sender uses `DD=0` for original-compatible RGB565 and `DD=24` (decimal, `0x18`) for RGB888. The patched receiver also accepts explicit `DD=16` (`0x10`).

USER bit `0x0001` is READY, `0x0004` means ready for IMAGE pixel data, the capability bit `0x0008` advertises RGB888 support, and `0x0010` invites quad writes (the FPGA app sets it while SW6 is down). The ESP32 waits for the IMAGE bit after sending the mailbox. It respects RX_FREE and never writes more than 4,080 payload bytes per transaction (one DMA descriptor including the header). Since header values are captured before the transaction's payload, bytes just sent are subtracted from the cached free-space count.

**Image payload.** `SpiLink::sendPixels` streams the image in chunks. While one chunk is on the wire (polled transfer, no interrupt), the next is copied from PSRAM into a second DMA buffer. Those two buffers are separate from the status-poll buffer: when they were shared, every poll between chunks zeroed 8 bytes of a prepared quad chunk. A status poll runs only when the known free space drops below 512 bytes, and it never sleeps. The old loop's `delay(1)` and per-chunk copy had cut the link to 11 Mbit/s once the FPGA emptied its FIFO faster than the link filled it. With quad pins configured and the `0x0010` bit set, each chunk is a **quad write**: command `0x81` on MOSI, then the payload on MOSI/MISO/IO2/IO3 (high nibble first, IO3 = bit 7), half duplex, with no header. The FPGA releases MISO for it. Quad and single-line use two SPI devices on one bus, so CS (GPIO10) is driven by software. Measured on the FPGA: 66.6 Mbit/s quad (24.6 ms per RGB565 image), 19.3 Mbit/s single-line (84.9 ms). The serial log prints `[spi] <bytes> in <ms> (<Mbit/s>), quad|single-line, <writes> writes, <polls> polls` per image.

Both pixel formats are row-major, top-left first. RGB565 is high byte first; RGB888 is R, G, B with no alpha, padding, or file header. The receiver replies `IMAGE <index> <bytes> bytes crc32=<hex>`, followed by its existing `CLASS ...` output. Stalled transfers and missing receipts produce HTTP errors, and CRC mismatches never report success. Reset the FPGA after a failed partial SPI transfer if it does not recover.

## What the linked test programs actually do

The linked [`esp_screen_CNN`](https://github.com/CaseyRasor/ECE544_Final_Project/tree/integration/esp_screen_CNN) is **the FPGA's MicroBlaze application**, not ESP32 firmware. Its configured [image application](https://github.com/CaseyRasor/ECE544_Final_Project/blob/91f328bb201fb393c0c53f965999362a8e8d897e/sw/apps/test_mbwb_esp_image_freertos.c) receives images over SPI, streams rows to an ST7796S LCD, averages 320×320 down to 64×64, runs MobileNet CNN inference, measures timings, displays class/scores/PASS-or-FAIL, holds results for three seconds, and returns CRC and classification text.

The ESP32 code is in [`PlatformIO/ESP32_bridge`](https://github.com/CaseyRasor/ECE544_Final_Project/tree/integration/PlatformIO/ESP32_bridge). It sends embedded test photos selected over the serial console; it also provides console echo, status, clock, mailbox, bulk-throughput, and CRC test commands. At the inspected commit it does not receive images over Wi-Fi. This project supplies that missing web upload path.

The Svelte/Vite + LittleFS structure follows [jvandag/ESP32-Web-App-Test](https://github.com/jvandag/ESP32-Web-App-Test), inspected at `5e7b57cc09da7978f3ad870b29e41f8a7cfd9dad`, with the ESP32 display, LEDs, and WebSockets omitted.

## Reading the source

The source includes detailed comments explaining the implementation and its assumptions. A useful reading order is:

1. `web/src/App.svelte`: UI state, asynchronous file loading, square-crop controls, preview preparation, HTTP upload, and status/error handling. Svelte `$state`, `$derived`, and `$effect` connect the controls to the processing functions.
2. `web/src/image.js`: source-pixel crop geometry, canvas resizing, alpha composition, RGB565 packing, RGB888 packing, and reconstructing the selected precision for preview.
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

For laptop camera streaming, connect the laptop to the ESP32 and open `http://localhost:5173` (or the localhost port Vite prints). Select **Video mode**, click **Start video**, and grant camera access. The browser sends the newest available center-cropped 320×320 RGB565 frame after each receipt, with one upload in flight and no FPS cap. The receiving task can replace an undisplayed frame in the spare DDR2 buffer while the LCD draws. The LCD task waits when the spare buffer is being written. A frame becomes available for drawing only after its CRC passes and the FPGA finishes classification. The page reports FPGA acceptance and LCD completion rates separately. **Stop video** and **Picture mode** both release the camera. This uses the existing bitstream and quad SPI wiring.

Video frames use `POST /api/image?mode=video&depth=16` with the usual multipart `image` field. The ESP32 requires FPGA capability bit `0x0040` and sends the RGB565 image mailbox with label `0xFF`. FPGA capability bit `0x0080` enables depth selector `0x80`, which adds a four-byte little-endian CRC-32 trailer to the SPI payload. `IMAGE` confirms validation and classification, while `VIDEO ERROR <index>` indicates failure. The ESP32 exposes the rolling LCD completion counter from `USER[15:8]` as `videoDisplayed` in status and video receipts. The browser samples that counter while streaming, so the last receipt may precede the last LCD completion. With a receiver advertising only `0x0040`, the ESP32 uses selector `0x00` and the receipt follows drawing.

Enable **JPEG compression** in **Video mode** to set the quality from 1% to 100% (default 95%). The browser JPEG-encodes the same square frames and the FPGA decodes them before preparing CNN input. The local uploader sends `POST /api/image?mode=video&format=jpeg&bytes=<count>` and the cloud uploader sends JPEG frames through its WebSocket. JPEG video uses the JPEG mailbox with the live-video label `0xFF`, the same length header and padding, and requires FPGA capability `0x0002`. It needs `final_application` (or the earlier `ddr2_test`) on the FPGA. With compression off, video uses uncompressed RGB565.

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

The browser tests use installed Microsoft Edge and exercise desktop and mobile layouts with a mocked HTTP endpoint. The native SPI tests require Visual Studio C++ Build Tools and compile the production SPI implementation against a fake FPGA peer. They exercise the Feather configuration with both depths, legacy receivers, quad-capability fallback, unchanged payloads, FIFO backpressure, CRC mismatch, missing replies, bad sync, and receiver stalls. The receiver patch was checked against the upstream source; a Vitis build and end-to-end hardware verification are still required.

## Cloudflare deployment

The Cloudflare build serves the photo uploader and live camera page through a WebSocket relay for one ESP32 and one browser at a time. The ESP32 joins an internet-connected Wi-Fi network and grants permission for one browser session. In **Picture mode**, crop the image and choose JPEG with adjustable quality, or disable JPEG to use RGB565 or RGB888. **Video mode** sends one 320 × 320 JPEG or RGB565 frame at a time after each matching FPGA receipt. The preview stays on when the ESP32 is unavailable. Use **Retry ESP32 connection** to start sending without reopening the camera. The relay releases permission when the browser stops, disconnects, or reaches 15 minutes. Local uploads are paused while the ESP32 holds a hosted session.

Photo uploads show JPEG encode time when enabled, SPI payload transfer, FPGA preparation, CNN input loading and classification, and the total from sending the image to receiving the prediction or error. The LCD duration appears separately after the display finishes and never changes the total. Hosted one-way network times are estimates based on a clock sample from Cloudflare and the ESP32's synchronized clock. FPGA preparation and CNN input writes can overlap SPI receive, so the stage measurements should not be added to calculate the total. The CNN timing includes measured software input writes. Hardware downscaler input writes overlap SPI receive. Live video reports the per-frame prediction timings and the LCD completion rate because queued video frames can be replaced before display. `final_application` supplies the FPGA timing fields.

### Deploy the `prod` branch

1. In Cloudflare **Workers & Pages → Create application → Continue with GitHub**, select this uploader repository. Use `prod` as the production branch, `esp32-image-uploader` as the Worker name, and leave the root directory at the repository root. Use Node.js 22.12+ for the build.
2. Set the build command to `npm ci --prefix web && npm run build:cloud --prefix web`. Set the deploy command to `npm run deploy:cloud --prefix web`. These use the checked-in [Wrangler configuration](wrangler.jsonc) to deploy the page and Durable Object together.
3. Add the Worker **secret** `DEVICE_TOKEN`, a 64-character lowercase hex string. Generate it on your computer with `node -p "require('node:crypto').randomBytes(32).toString('hex')"`. Use the same value in the ESP32 firmware configuration.
4. In the Worker's **Settings → Domains & Routes**, add a **Custom Domain** such as `camera.example.com`. You can also test using the Worker's `workers.dev` hostname. The phone page and ESP32 connection use the same hostname.

The checked-in [Wrangler configuration](wrangler.jsonc) sets `PUBLIC_CAMERA` to `"true"`, so visitors can start video without an access key. To require a key, set `PUBLIC_CAMERA` to `"false"`, generate a separate 64-character hex value as the Worker secret `CAMERA_TOKEN`, and deploy. Visitors then enter that value as their **Camera access key**.

### Configure the ESP32

1. Configure station Wi-Fi and Cloudflare in the same Git-ignored `include/secrets.h`. Use `include/secrets.example.h` as a template. Set `CLOUD_URL` to `wss://camera.example.com/api/device`, set `CLOUD_DEVICE_TOKEN` to the Worker `DEVICE_TOKEN`, and set `CLOUD_ROOT_CA` to the PEM root CA that validates the certificate served at that hostname. Use the root from the issuing CA's repository. Check the live certificate chain because the issuer can vary by hostname. Uncomment `#define ESP32_CLOUD_CAMERA_ENABLED 1` once configured. The ESP32 synchronizes its clock using NTP before opening the TLS connection.
2. Rebuild and upload the firmware for your board. The Worker requires firmware with support for hosted photo uploads and session permission. With `final_application` running on the FPGA, check for `[cloud] connected` in the ESP32's 115200-baud serial log. From a phone on cellular, open the HTTPS hostname, enter the camera access key if prompted, and select **Start video**. Check that a prediction appears and the FPGA LCD follows the camera. Start from a second phone while the first is streaming and verify that it reports the ESP32 is in use.

For a local Cloudflare bundle check, run `npm run build:cloud --prefix web` followed by `npm run deploy:cloud --prefix web -- --dry-run`.

### Watching the FPGA camera (`/api/watch`)

In camera mode (FPGA SW15 up, SW14 down) anyone can open the watch page; the relay accepts up to 20 viewers. While at least one viewer is connected, the ESP32 sends the FPGA a keep-alive and the current viewer count (mailbox `0x04`/`0x0480NNNN`; the count shows on the FPGA's 7-segment display). It reads the FPGA's frames with quad SPI reads and forwards them unchanged:

- The FPGA encodes each 320×320 frame in hardware (`jpeg_enc.sv`) and sends a `CAMJPEG <seq> <len> <class> <quality> ...` line, then the file. The rest of the line describes the LCD's bands: verdict, the four scores, zoom, CNN time, results/s and flags. With FPGA SW5 up it sends raw RGB565 (`CAMFRAME`) instead, and the ESP32 encodes it (~7.6 fps).
- The device sends the relay `CAM1` frames (12-byte header; byte 10 = length of the LCD info ahead of the JPEG, 0 from older FPGA apps). The relay sends each frame to every viewer that has acknowledged its earlier ones, with a window of 12, so a slow viewer skips frames instead of falling behind.
- The viewer page plays frames out on its own clock (one average interval apart, the oldest dropped past four waiting) and draws the LCD's bands around the picture.
- **JPEG quality slider** (5–95%, default 70 = `STREAM_DEFAULT_QUALITY`): any viewer can set it, and it applies to everyone. It goes from the relay to the ESP32 (packet `[8, q, 0]`), then to the FPGA in the keep-alive (`0x048QNNNN`, bits 16–22), where `final_application` reloads the encoder's tables. The ESP32 also uses it for its own encoder (SW5 up). Older firmware and FPGA apps ignore it.
- **Drop oldest:** when the upload falls behind, the ESP32 drops the oldest frame waiting to be sent, not the new one (`STREAM_QUEUE_DEPTH=9`, `STREAM_DROP_OLDEST=1`; up to 11 PSRAM frame buffers). The 10 s `[stream]` log counts "evicted (oldest)".

Measured 2026-12-07: **~26 fps** to viewers (hardware JPEG, ~9 KB frames). In the ESP32's `[stream]` log line, `sent (avg ~10 ms)` is healthy. Hundreds of ms means the TCP send buffer is too small (see `esp32s3_idf` above).

Browser video to the FPGA also runs on a clock: the sender captures at the receipt rate and keeps the device window (up to 12 frames) full less one. It reaches **~18.5 fps** at 14 KB frames, limited by the FPGA handling one frame at a time.

### WebRTC compatibility

Espressif's [ESP32-S3 peer demo](https://github.com/espressif/esp-webrtc-solution/tree/main/solutions/peer_demo) demonstrates a data channel on ESP-IDF 5.4. This project currently builds with Arduino-ESP32 2.0.17 on ESP-IDF 4.4. A direct phone-to-ESP32 connection needs a separate newer firmware target, browser-to-device signaling, and ICE with a TURN fallback. The first hardware check should exchange a short message with a phone on cellular, then receive a 204,800-byte RGB565 frame into PSRAM using bounded chunks before handing it to the existing SPI driver.
