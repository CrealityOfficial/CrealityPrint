#!/usr/bin/env bash

set -euo pipefail

usage() {
    cat <<'EOF'
Usage:
  scripts/build_flatpak_arm_lima.sh [VERSION] [APP_NAME] [RTYPE]

Examples:
  scripts/build_flatpak_arm_lima.sh 7.1.0.123 CrealityPrint Beta

Environment overrides:
  LIMA_VM_NAME        Lima VM name. Default: flatpak-arm
  LIMA_TEMPLATE       Lima template used when the VM does not exist. Default: template:ubuntu-24.04
  LIMA_CPUS           VM CPU count. Default: 4
  LIMA_MEMORY_GIB     VM memory in GiB. Default: 10 (subject to host reserve)
  LIMA_DISK_GIB       VM disk size in GiB. Default: 100 (new VMs only)
  HOST_RESERVED_GIB   Host memory kept outside the VM. Default: 6
  BUILD_JOBS          Build parallelism inside the VM. Default: 3
  FLATPAK_STATE_DIR   Optional persistent guest cache. Default: temporary per build
  KEEP_LIMA_RUNNING   Set to 1 to keep the VM running after the build. Default: 0
EOF
}

die() {
    echo "ERROR: $*" >&2
    exit 1
}

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
    usage
    exit 0
fi

if [[ "$(uname -s)" != "Darwin" ]]; then
    die "this script must run on the Apple Silicon macOS host, not inside Linux or Windows"
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

VERSION="${1:-}"
APP_NAME="${2:-CrealityPrint}"
RTYPE="${3:-Beta}"

if [[ -z "${VERSION}" ]]; then
    if git -C "${ROOT_DIR}" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
        TAG_NAME="$(git -C "${ROOT_DIR}" describe --tags --abbrev=0 2>/dev/null || echo 7.1.0)"
        TAGNUMB="$(git -C "${ROOT_DIR}" rev-list HEAD --count)"
        VERSION="${TAG_NAME}.${TAGNUMB}"
    else
        VERSION="7.1.0.local"
    fi
fi

VM_NAME="${LIMA_VM_NAME:-flatpak-arm}"
LIMA_TEMPLATE="${LIMA_TEMPLATE:-template:ubuntu-24.04}"
LIMA_DISK_GIB="${LIMA_DISK_GIB:-100}"
HOST_RESERVED_GIB="${HOST_RESERVED_GIB:-6}"

if command -v limactl >/dev/null 2>&1; then
    LIMACTL="$(command -v limactl)"
elif [[ -x "${HOME}/.local/bin/limactl" ]]; then
    LIMACTL="${HOME}/.local/bin/limactl"
else
    die "limactl not found. Install Lima first or add limactl to PATH"
fi

HOST_MEM_GIB=$(($(sysctl -n hw.memsize) / 1024 / 1024 / 1024))
VM_CPUS="${LIMA_CPUS:-4}"
VM_MEMORY_GIB="${LIMA_MEMORY_GIB:-10}"
if (( VM_MEMORY_GIB > HOST_MEM_GIB - HOST_RESERVED_GIB )); then
    VM_MEMORY_GIB=$((HOST_MEM_GIB - HOST_RESERVED_GIB))
fi
(( VM_MEMORY_GIB >= 2 )) || die "Insufficient memory for Lima"
BUILD_JOBS="${BUILD_JOBS:-3}"
BUNDLE_NAME="${APP_NAME}-V${VERSION}-linux-aarch64-${RTYPE}.flatpak"
[[ "$BUNDLE_NAME" != */* ]] || die "Invalid bundle name"
FLATPAK_STATE_DIR="${FLATPAK_STATE_DIR:-}"
GUEST_ROOT=""
stop_vm() {
    local result=$?
    if [[ "$GUEST_ROOT" =~ ^/var/tmp/creality-flatpak\.[a-zA-Z0-9]+$ ]]; then
        "$LIMACTL" shell "$VM_NAME" rm -rf -- "$GUEST_ROOT" || result=1
    fi
    if [[ "${KEEP_LIMA_RUNNING:-0}" == "1" ]]; then
        echo "KEEP_LIMA_RUNNING=1, leave Lima VM '${VM_NAME}' running."
        return "$result"
    fi
    echo "Stopping Lima VM '${VM_NAME}'..."
    "$LIMACTL" stop "$VM_NAME" || result=1
    exit "$result"
}

status=$("$LIMACTL" list --format '{{.Name}} {{.Status}}' | awk -v vm="$VM_NAME" '$1 == vm {print $2}')
[[ -z "$status" || "$status" == Stopped ]] || die "$VM_NAME is $status, refusing to interrupt it"
trap stop_vm EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if [[ -z "$status" ]]; then
    echo "Creating Lima VM '${VM_NAME}' with ${VM_CPUS} CPUs, ${VM_MEMORY_GIB}GiB memory, ${LIMA_DISK_GIB}GiB disk..."
    "${LIMACTL}" start --tty=false \
        --name "${VM_NAME}" \
        --arch aarch64 \
        --cpus "${VM_CPUS}" \
        --memory "${VM_MEMORY_GIB}" \
        --disk "${LIMA_DISK_GIB}" \
        --set '.containerd.user = false' \
        "${LIMA_TEMPLATE}"
else
    "$LIMACTL" edit --tty=false --cpus "$VM_CPUS" --memory "$VM_MEMORY_GIB" --set '.containerd.user = false' "$VM_NAME"
    "$LIMACTL" start --tty=false "$VM_NAME"
fi

GUEST_ROOT=$("$LIMACTL" shell "$VM_NAME" mktemp -d /var/tmp/creality-flatpak.XXXXXXXX)
[[ "$GUEST_ROOT" =~ ^/var/tmp/creality-flatpak\.[a-zA-Z0-9]+$ ]] || die "Invalid guest workspace"
FLATPAK_STATE_DIR="${FLATPAK_STATE_DIR:-$GUEST_ROOT/build/state}"

echo "Build settings:"
echo "  VM:       ${VM_NAME}"
echo "  CPUs:     ${VM_CPUS}"
echo "  Memory:   ${VM_MEMORY_GIB}GiB"
echo "  Jobs:     ${BUILD_JOBS}"
echo "  Version:  ${VERSION}"
echo "  App:      ${APP_NAME}"
echo "  RTYPE:    ${RTYPE}"
echo

"${LIMACTL}" shell "${VM_NAME}" bash -s -- \
    "${ROOT_DIR}" "${VERSION}" "${APP_NAME}" "${RTYPE}" "${BUILD_JOBS}" "${GUEST_ROOT}" "${FLATPAK_STATE_DIR}" <<'GUEST_SCRIPT'
set -euo pipefail

HOST_ROOT="$1"
VERSION="$2"
APP_NAME="$3"
RTYPE="$4"
BUILD_JOBS="$5"
GUEST_ROOT="$6"
FLATPAK_STATE_DIR="$7"

if [[ "$(uname -m)" != "aarch64" ]]; then
    echo "ERROR: guest architecture must be aarch64, got $(uname -m)" >&2
    exit 1
fi

if command -v growpart >/dev/null 2>&1 && command -v resize2fs >/dev/null 2>&1; then
    sudo growpart /dev/vda 1 >/dev/null 2>&1 || true
    sudo resize2fs /dev/vda1 >/dev/null 2>&1 || true
fi

if ! command -v flatpak-builder >/dev/null 2>&1 || ! command -v flatpak >/dev/null 2>&1 || ! command -v ccache >/dev/null 2>&1; then
    echo "Installing Flatpak build tools inside the Lima VM..."
    sudo apt-get update
    sudo env DEBIAN_FRONTEND=noninteractive apt-get install -y \
        flatpak flatpak-builder git git-lfs python3 python3-pip \
        ca-certificates curl rsync jq gettext desktop-file-utils \
        build-essential cmake ninja-build file unzip xz-utils bzip2 patch ccache
fi

for tool in flatpak flatpak-builder python3 git; do
    command -v "${tool}" >/dev/null 2>&1 || {
        echo "ERROR: ${tool} is not installed inside the Lima VM" >&2
        exit 1
    }
done

sudo flatpak remote-add --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo

if ! flatpak list --runtime --columns=application,branch,arch | grep -q $'org.gnome.Platform\t50\taarch64' ||
   ! flatpak list --runtime --columns=application,branch,arch | grep -q $'org.gnome.Sdk\t50\taarch64' ||
   ! flatpak list --runtime --columns=application,branch,arch | grep -q $'org.freedesktop.Sdk.Extension.llvm21\t25.08\taarch64'; then
    echo "Installing Flatpak runtimes inside the Lima VM..."
    sudo flatpak install -y flathub \
        org.gnome.Platform//50 \
        org.gnome.Sdk//50 \
        org.freedesktop.Sdk.Extension.llvm21
fi

echo "Syncing source into guest disk..."
# The manifest imports ../ twice. Keep the builder, repo and cache outside that tree.
mkdir -p "${GUEST_ROOT}/src"
rsync -a --delete \
    --exclude='/Community/' \
    --exclude='/output/' \
    --exclude='.git/' \
    --exclude='.flatpak-builder/' \
    --exclude='build/' \
    --exclude='build-tests/' \
    --exclude='build_check_*/' \
    --exclude='out/' \
    --exclude='deps/DL_CACHE/' \
    --exclude='deps/build*/' \
    "${HOST_ROOT}/" "${GUEST_ROOT}/src/"

cd "${GUEST_ROOT}/src"

export BUILD_JOBS FLATPAK_STATE_DIR
bash scripts/build_flatpak_linux.sh "$VERSION" "$APP_NAME" "$RTYPE" "$GUEST_ROOT/build"
GUEST_SCRIPT

mkdir -p "${ROOT_DIR}/build"
"${LIMACTL}" copy "${VM_NAME}:${GUEST_ROOT}/build/${BUNDLE_NAME}" "${ROOT_DIR}/build/${BUNDLE_NAME}"

echo
echo "Build finished successfully."
echo "Host bundle: ${ROOT_DIR}/build/${BUNDLE_NAME}"
