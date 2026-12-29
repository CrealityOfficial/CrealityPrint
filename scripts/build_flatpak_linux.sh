#!/usr/bin/env bash
# Run from a clean checkout. Keep builder state outside the manifest source tree.
set -euo pipefail
VERSION="${1:?version required}"
APP_NAME="${2:?app name required}"
RTYPE="${3:?release type required}"
ARCH="$(uname -m)"
case "$ARCH" in
    x86_64|aarch64) ;;
    *) echo "Unsupported architecture: $ARCH" >&2; exit 1 ;;
esac
BUILD_JOBS="${BUILD_JOBS:-$(nproc)}"
BUILD_ROOT="${4:?external build directory required}"
FLATPAK_STATE_DIR="${FLATPAK_STATE_DIR:-$BUILD_ROOT/state}"
BUNDLE_NAME="${APP_NAME}-V${VERSION}-linux-${ARCH}-${RTYPE}.flatpak"
[[ "$BUNDLE_NAME" != */* ]] || exit 1

export FLATPAK_BUILDER_N_JOBS="${BUILD_JOBS}"
export CMAKE_BUILD_PARALLEL_LEVEL="${BUILD_JOBS}"

APP_ID="io.github.crealityofficial.CrealityPrint"
SOURCE_MANIFEST="flatpak/${APP_ID}.yml"
FLATPAK_BUILD_DIR="${BUILD_ROOT}/builder"
FLATPAK_REPO_DIR="${BUILD_ROOT}/repo"
GENERATED_MANIFEST="flatpak/${APP_ID}.generated.yml"
BUNDLE_PATH="${BUILD_ROOT}/${BUNDLE_NAME}"

mkdir -p "${BUILD_ROOT}" "${FLATPAK_REPO_DIR}" "${FLATPAK_STATE_DIR}"
cp "${SOURCE_MANIFEST}" "${GENERATED_MANIFEST}"

python3 - "${GENERATED_MANIFEST}" "${VERSION}" "${RTYPE}" <<'PY'
from pathlib import Path
import re
import shlex
import sys

path = Path(sys.argv[1])
version = sys.argv[2]
rtype = sys.argv[3]
text = path.read_text()
# Direct manifest builds follow version.inc. CI supplies both values explicitly.
anchor = "-DBBL_RELEASE_TO_PUBLIC=1"
if text.count(anchor) != 1:
    raise SystemExit("Expected one CrealityPrint CMake invocation")
options = shlex.join([f"-DCREALITYPRINT_VERSION={version}", f"-DPROJECT_VERSION_EXTRA={rtype}"])
text = text.replace(anchor, f"{options} {anchor}")
text = re.sub(r"\n\s*rm -r /run/build/creality_deps/external-packages\s*\n", "\n", text)
path.write_text(text)
PY

echo "Flatpak build environment:"
echo "  arch: $(uname -m)"
echo "  flatpak: $(flatpak --version)"
echo "  flatpak-builder: $(flatpak-builder --version)"
echo "  jobs: ${BUILD_JOBS}"
echo "  state: ${FLATPAK_STATE_DIR}"
echo

flatpak-builder \
    --force-clean \
    --jobs="${BUILD_JOBS}" \
    --disable-updates \
    --state-dir="${FLATPAK_STATE_DIR}" \
    --arch="$ARCH" \
    --install-deps-from=flathub \
    --repo="${FLATPAK_REPO_DIR}" \
    "${FLATPAK_BUILD_DIR}" \
    "${GENERATED_MANIFEST}"

rm -f "${BUNDLE_PATH}"
flatpak build-bundle \
    --arch="$ARCH" \
    --runtime-repo=https://dl.flathub.org/repo/flathub.flatpakrepo \
    "${FLATPAK_REPO_DIR}" \
    "${BUNDLE_PATH}" \
    "${APP_ID}"

echo
echo "Flatpak bundle created:"
ls -lh "${BUNDLE_PATH}"
