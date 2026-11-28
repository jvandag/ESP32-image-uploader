#!/usr/bin/env bash
# Build the static Svelte application into the ESP32's filesystem source folder.
# Run with Bash on Linux/macOS or Git Bash on Windows; no board is needed here.
# The deployment script calls this same entry point so both build paths agree.

# -e stops after an unsuccessful command, -u catches unset variables, and
# pipefail makes a pipeline fail if any command in it fails. Together these
# prevent a failed dependency install from being mistaken for a successful build.
set -euo pipefail

# ${0##*/} removes all directory components from the invoked script name.
# Printing usage has no side effects, so --help is safe without Node installed.
usage() {
  printf 'Usage: bash %s [--skip-install]\n' "${0##*/}"
}

# Normally npm ci recreates dependencies using the exact lockfile versions.
# --skip-install is an opt-in shortcut for repeated builds of unchanged deps.
skip_install=false
while (($#)); do
  # $# counts remaining arguments; $1 is the argument currently being parsed.
  # Reject unknown flags instead of silently building with unexpected settings.
  case "$1" in
    --skip-install) skip_install=true ;;
    -h|--help) usage; exit 0 ;;
    *) printf 'Unknown option: %s\n' "$1" >&2; usage >&2; exit 2 ;;
  esac
  shift
done

# BASH_SOURCE[0] identifies this file even when another Bash script calls it.
# Resolve its parent directory rather than assuming the terminal is in the repo.
# Quoting every path preserves spaces, such as "D:/Git Repos/..." on Windows.
project_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
if ! command -v npm >/dev/null 2>&1; then
  printf 'Node.js/npm was not found. Install Node.js and open a new terminal.\n' >&2
  exit 1
fi

# ERR prints context to stderr; the original failed command still causes exit.
# cd affects only this script process, not the terminal that launched it.
trap 'printf "Website build failed.\n" >&2' ERR
cd -- "$project_root/web"
# A missing node_modules overrides --skip-install, since Vite cannot run yet.
# Vite and Svelte are devDependencies, so --include=dev is required even when
# NODE_ENV=production. Audit/funding messages are unnecessary for this build.
if [[ "$skip_install" == false || ! -d node_modules ]]; then
  printf 'Installing website dependencies from package-lock.json...\n'
  npm ci --include=dev --no-audit --no-fund
fi

printf 'Building the website...\n'
# package.json delegates to Vite. vite.config.js sends its output to ../data,
# which PlatformIO later packs into LittleFS. This step does not flash anything.
npm run build
printf 'Website ready in %s/data.\n' "$project_root"
