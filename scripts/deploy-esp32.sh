#!/usr/bin/env bash
# Refresh the browser application, compile the ESP32 firmware and LittleFS
# image, then upload both to the same serial port. This changes only the ESP32;
# the separate FPGA receiver patch must still be applied/built through Vitis.
# Examples:
#   bash scripts/deploy-esp32.sh
#   bash scripts/deploy-esp32.sh --port COM5 --skip-install
#   bash scripts/deploy-esp32.sh --port /dev/ttyUSB0

# Abort on failed commands, missing variables, or a failed pipeline component.
# This is especially important here: a bad build must not proceed to flashing.
set -euo pipefail

# The help text lists flags accepted by the argument parser below.
usage() {
  printf 'Usage: bash %s --port PORT [--skip-install] [--environment NAME] [--platformio PATH]\n' "${0##*/}"
}

# Keep the workspace's selected default device. --port overrides COM10 for
# another ESP32; choose its port carefully when the FPGA is also connected.
port='COM10'
# The environment selects a named [env:...] section in platformio.ini.
environment='adafruit_feather_esp32_v2'
# An empty executable means "discover PlatformIO" rather than a fixed install.
pio_executable=''
skip_install=false
while (($#)); do
  case "$1" in
    --port|--environment|--platformio)
      # These options consume a value too. Check the argument count BEFORE
      # reading $2 so set -u does not turn a missing value into an opaque error.
      if (($# < 2)) || [[ -z "$2" || "$2" == --* ]]; then
        printf 'Missing value for %s.\n' "$1" >&2; usage >&2; exit 2
      fi
      case "$1" in
        --port) port="$2" ;;
        --environment) environment="$2" ;;
        --platformio) pio_executable="$2" ;;
      esac
      # One shift consumes the value; the shift after the case consumes the flag.
      shift
      ;;
    --skip-install) skip_install=true ;;
    -h|--help) usage; exit 0 ;;
    *) printf 'Unknown option: %s\n' "$1" >&2; usage >&2; exit 2 ;;
  esac
  shift
done

# This also guards against a future change that clears the default port.
if [[ -z "$port" ]]; then
  printf 'Specify the ESP32 serial port with --port (for example COM5 or /dev/ttyUSB0).\n' >&2
  usage >&2
  exit 2
fi

# Resolve paths from the script so invocation works from any current directory.
project_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
if [[ -n "$pio_executable" ]]; then
  # Honor an explicit executable/name first and fail if it cannot be found.
  if ! pio_executable="$(command -v "$pio_executable")"; then
    printf 'The specified PlatformIO executable was not found.\n' >&2
    exit 1
  fi
else
  # Either CLI name can be installed on PATH. The final true permits an empty
  # result under set -e, letting us try the VS Code installation next.
  pio_executable="$(command -v pio || command -v platformio || true)"
  if [[ -z "$pio_executable" ]]; then
    # PlatformIO normally maintains its own Python environment under this core
    # directory. Its executable is in bin on Unix and Scripts on Windows.
    core_directory="${PLATFORMIO_CORE_DIR:-$HOME/.platformio}"
    for candidate in "$core_directory/penv/bin/platformio" "$core_directory/penv/bin/pio" "$core_directory/penv/Scripts/platformio.exe"; do
      # -x checks executability; merely finding a directory/file is insufficient.
      if [[ -x "$candidate" ]]; then
        pio_executable="$candidate"
        break
      fi
    done
  fi
  if [[ -z "$pio_executable" ]]; then
    printf 'PlatformIO was not found. Install it or supply --platformio /path/to/platformio.\n' >&2
    exit 1
  fi
fi

# Resolve an explicit relative executable path before changing directories.
# Otherwise --platformio ./tools/pio could stop working after cd to the repo.
if [[ "$pio_executable" == */* ]]; then
  pio_executable="$(cd -- "$(dirname -- "$pio_executable")" && pwd)/$(basename -- "$pio_executable")"
fi

trap 'printf "Deployment failed; remaining steps were not run.\n" >&2' ERR
cd -- "$project_root"
# Build the latest Svelte source first. Forward the dependency shortcut only
# when requested; invoking a separate Bash process keeps its cd isolated.
if [[ "$skip_install" == true ]]; then
  bash "$project_root/scripts/build-website.sh" --skip-install
else
  bash "$project_root/scripts/build-website.sh"
fi

# Prepare both images before changing the board. Any failed command stops here.
# The first command compiles C++ and creates firmware.bin. buildfs packs the
# freshly generated data/ assets into littlefs.bin using the partition table.
printf 'Building ESP32 firmware...\n'
"$pio_executable" run --environment "$environment"
printf 'Building the website filesystem image...\n'
"$pio_executable" run --environment "$environment" --target buildfs

printf 'Uploading firmware to %s... Close any serial monitor using this port.\n' "$port"
# PlatformIO can rebuild as part of upload, but the preceding build should make
# this an incremental check. Explicitly pass the port on BOTH flash commands.
"$pio_executable" run --environment "$environment" --target upload --upload-port "$port"
printf 'Uploading the latest website to %s...\n' "$port"
# Uploading firmware alone leaves the old website in flash. uploadfs is the
# separate operation that actually replaces the HTML, JS, and CSS on the ESP32.
"$pio_executable" run --environment "$environment" --target uploadfs --upload-port "$port"

# Reaching this point means both upload commands succeeded. Network settings
# come from secrets.h (or the example defaults), not from this deployment script.
printf 'Deployment complete. The ESP32 will restart and host the updated website.\n'
printf 'Default setup: join ESP32-Animal-Uploader (password animal320), then open http://192.168.4.1.\n'
printf 'If you configured Wi-Fi credentials, use the device IP or http://animal-uploader.local. Refresh your browser.\n'
