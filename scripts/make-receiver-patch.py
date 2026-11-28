"""Regenerate the receiver patch against a local checkout of the reference repo.

Usage: python scripts/make-receiver-patch.py path/to/ECE544_Final_Project
The generated patch is committed; users normally apply it directly with git apply.

This is a development-time text transformation, not an uploader/compiler. It
reads one upstream C source file, builds a modified copy in memory, and writes
only this project's unified diff. It never edits the source checkout passed in.

Each replacement asserts its expected occurrence count. That deliberately makes
upstream refactors fail loudly rather than emitting a partially applied or
potentially incompatible protocol change. Inspect and update the matching text
when adopting a newer version of the reference project.
"""
import difflib
from pathlib import Path
import sys

# Resolve this project's location from the script, independently of the shell's
# working directory. The first CLI argument points to a separate upstream clone.
root = Path(__file__).resolve().parents[1]
relative = 'sw/apps/test_mbwb_esp_image_freertos.c'
source = (Path(sys.argv[1]) / relative).read_text(encoding='utf-8')
# Preserve source as the unmodified diff base; updated accumulates replacements.
updated = source

def replace(before, after, count=1):
    """Replace an exact upstream snippet after checking its expected count.

    count=2 is used for the two READY-only status assignments; most other
    snippets should occur exactly once. A mismatched count aborts before the
    destination patch is written, leaving its previous version intact.
    """
    global updated
    if updated.count(before) != count:
        raise RuntimeError(f'Reference source changed: expected {count} occurrences of {before!r}')
    updated = updated.replace(before, after)

# First document the extended contract in the generated C file. The transport
# header, command bits, index, and expected-class fields remain unchanged;
# only the formerly zero mailbox low byte selects the new pixel representation.
replace(' *   1. ESP32 mailbox 0x02IILL00: II = image index, LL = expected class',
        ' *   1. ESP32 mailbox 0x02IILLDD: II = image index, LL = expected class\n'
        ' *      DD = 0 (legacy RGB565), 16 (RGB565), or 24 (RGB888).')
replace(' *   3. The ESP32 WRITEs 204,800 bytes: RGB565, high byte first, row-major.',
        ' *   3. The ESP32 WRITEs 204,800 RGB565 or 307,200 RGB888 bytes, row-major.\n'
        ' *      RGB565 is high byte first; RGB888 is R, G, B, with no alpha.\n'
        ' *      USER bit 0x0008 advertises this extension; the SPI header is unchanged.')
# Allocate a maximum-size row, not a full framebuffer: RGB888 requires 960
# bytes per row, whereas legacy RGB565 needs 640. The receiver still streams.
replace('#define IMG_ROW_BYTES       (IMG_W * 2U)', '#define IMG_ROW_BYTES       (IMG_W * 3U) /* maximum: RGB888 */')
# Advertise RGB888 support in an unused USER status bit so the ESP32 can reject
# a 24-bit request safely when talking to an older unpatched receiver.
replace('#define STATUS_IMAGE        0x0004U', '#define STATUS_IMAGE        0x0004U\n#define STATUS_RGB888       0x0008U /* capability, always advertised */')
# downscale_row retains the upstream 5x5 averaging and 64x64 CNN layout. Choose
# its channel source by depth: raw eight-bit row bytes for RGB888, expanded
# LCD RGB565 pixels for RGB565. This avoids quantizing 24-bit CNN input merely
# because the FPGA's separate LCD path uses a 16-bit display format.
replace('/* Add one RGB565 row to the 5x5 block sums; emit a CNN row every 5th image row. */\nstatic void downscale_row(u32 row)',
        '/* Preserve full RGB888 precision for CNN input; only the LCD uses RGB565. */\nstatic void downscale_row(u32 row, u32 depth)')
replace('''        u32 p  = row_px[x];
        u32 r5 = p >> 11, g6 = (p >> 5) & 0x3FU, b5 = p & 0x1FU;
        acc_r[bx] += (u16)((r5 << 3) | (r5 >> 2));
        acc_g[bx] += (u16)((g6 << 2) | (g6 >> 4));
        acc_b[bx] += (u16)((b5 << 3) | (b5 >> 2));''', '''        if (depth == 24U) {
            /* Preserve all source channel bits for the 5x5 CNN averages.
             * row_px is only the quantized LCD copy of these RGB888 bytes. */
            acc_r[bx] += row_bytes[3U * x];
            acc_g[bx] += row_bytes[3U * x + 1U];
            acc_b[bx] += row_bytes[3U * x + 2U];
        } else {
            /* Legacy RGB565 expands 5/6-bit channels to 8-bit values before
             * accumulating; the existing averaging stage below is unchanged. */
            u32 p = row_px[x];
            u32 r5 = p >> 11, g6 = (p >> 5) & 0x3FU, b5 = p & 0x1FU;
            acc_r[bx] += (u16)((r5 << 3) | (r5 >> 2));
            acc_g[bx] += (u16)((g6 << 2) | (g6 >> 4));
            acc_b[bx] += (u16)((b5 << 3) | (b5 >> 2));
        }''')
# Thread the mailbox depth into per-image processing. row_length selects the
# actual bytes to consume/checksum without changing the maximum buffer size.
replace('static void receive_image(u32 index, u32 label)', 'static void receive_image(u32 index, u32 label, u32 depth)')
replace('''    u32 crc = 0xFFFFFFFFU;
    u32 got = 0;''', '''    /* Consume the declared wire length, not the maximum row buffer size.
     * RGB565 rows are 640 bytes; RGB888 rows are 960, with no padding. */
    const u32 row_length = IMG_W * (depth == 24U ? 3U : 2U);
    u32 crc = 0xFFFFFFFFU;
    u32 got = 0;''')
# Capability is persistent in both idle and active-image status words. The
# existing READY/IMAGE handshake semantics remain compatible with old senders.
replace('MBWB_ESPSPI_setUserStatus(STATUS_READY | STATUS_IMAGE);',
        'MBWB_ESPSPI_setUserStatus(STATUS_READY | STATUS_IMAGE | STATUS_RGB888);')
replace('MBWB_ESPSPI_setUserStatus(STATUS_READY);',
        'MBWB_ESPSPI_setUserStatus(STATUS_READY | STATUS_RGB888);', count=2)
# Read/checksum only the declared wire format, not unused bytes in the row
# buffer. The IMAGE receipt's total byte count already comes from read_exact.
replace('read_exact(row_bytes, IMG_ROW_BYTES, &got)', 'read_exact(row_bytes, row_length, &got)')
replace('crc_update(crc, row_bytes, IMG_ROW_BYTES)', 'crc_update(crc, row_bytes, row_length)')
# Build the LCD's RGB565 copy independently: truncate RGB888 only for display,
# while keeping row_bytes intact for CRC and full-precision CNN downsampling.
replace('''            row_px[x] = (u16)((row_bytes[2U * x] << 8) | row_bytes[2U * x + 1U]);''', '''            if (depth == 24U) {
                /* Convert only the LCD copy; CRC and CNN retain raw RGB888. */
                const u8 *rgb = &row_bytes[3U * x];
                row_px[x] = (u16)(((u32)(rgb[0] >> 3) << 11) |
                                 ((u32)(rgb[1] >> 2) << 5) | (rgb[2] >> 3));
            } else {
                row_px[x] = (u16)((row_bytes[2U * x] << 8) | row_bytes[2U * x + 1U]);
            }''')
replace('downscale_row(row);', 'downscale_row(row, depth);')
# Legacy mailbox DD=0 still means RGB565. Explicit DD=16 is also accepted;
# DD=24 enables RGB888. Unsupported selectors never start an image receive.
# The doubled backslashes below emit literal C \\r\\n escapes in the patch,
# rather than inserting actual line breaks inside the generated C string.
replace('''                receive_image((mailbox >> 16) & 0xFFU, (mailbox >> 8) & 0xFFU);''', '''                /* The formerly reserved low mailbox byte selects pixel depth.
                 * Old senders leave it zero; unsupported values start no RX. */
                u32 depth = mailbox & 0xFFU;
                if (depth == 0U) depth = 16U; /* original sender */
                if (depth != 16U && depth != 24U) {
                    reply("IMAGE error unsupported depth\\r\\n");
                    continue;
                }
                receive_image((mailbox >> 16) & 0xFFU, (mailbox >> 8) & 0xFFU, depth);''')

# Emit a standard git-apply-compatible unified diff with a/ and b/ paths.
# keepends preserves line boundaries, and explicit LF output makes the patch
# portable between Windows and Unix checkouts. No compiler or board is used.
destination = root / 'fpga'
destination.mkdir(exist_ok=True)
patch = ''.join(difflib.unified_diff(source.splitlines(keepends=True), updated.splitlines(keepends=True),
                                   fromfile='a/' + relative, tofile='b/' + relative))
(destination / 'receiver-rgb888.patch').write_text(patch, encoding='utf-8', newline='\n')
print('Generated fpga/receiver-rgb888.patch')
