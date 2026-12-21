#!/usr/bin/env bash
set -euo pipefail

APP_NAME="CrealityPrint"

script_dir=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
bundle_path="${1:-}"

if [ -z "$bundle_path" ]; then
    bundle_path=$(find "$script_dir" -maxdepth 1 -type f -name 'CrealityPrint-Linux-flatpak_*.flatpak' -printf '%T@ %p\n' 2>/dev/null | sort -nr | awk 'NR == 1 {print $2}')
fi

if [ -z "$bundle_path" ] || [ ! -f "$bundle_path" ]; then
    echo "Could not find a CrealityPrint flatpak bundle."
    echo "Usage: $0 /path/to/CrealityPrint-Linux-flatpak_*.flatpak"
    exit 1
fi

if ! command -v flatpak >/dev/null 2>&1; then
    echo "flatpak is not installed. Please install flatpak first."
    exit 1
fi

install_scope="${CREALITYPRINT_FLATPAK_INSTALLATION:-user}"
case "$install_scope" in
    user)
        flatpak_install_args=(--user)
        ;;
    system)
        flatpak_install_args=(--system)
        ;;
    *)
        echo "CREALITYPRINT_FLATPAK_INSTALLATION must be 'user' or 'system'."
        exit 1
        ;;
esac

echo "Installing $APP_NAME from $bundle_path..."
flatpak install "${flatpak_install_args[@]}" -y "$bundle_path"

echo "$APP_NAME has been installed."
