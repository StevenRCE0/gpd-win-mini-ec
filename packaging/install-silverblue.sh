#!/usr/bin/env bash
# Install gpd-win-mini-ec as a single Fedora Silverblue akmod layer.
# Usage:
#   ./packaging/install-silverblue.sh          # install from Fedora COPR (default)
#   ./packaging/install-silverblue.sh --local  # install locally built RPMs from dist/
# Reuses an existing enrolled MOK key from ~/gpd-kbd-hack/mok/ if /etc/pki/akmods
# is not yet configured, and removes the temporary manual systemd unit if present.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(dirname "$HERE")"
DIST="$REPO/dist"
MODE="${1:---copr}"

if [[ "$MODE" == "--local" ]]; then
    if ! ls "$DIST"/akmod-gpd-win-mini-ec-*.rpm >/dev/null 2>&1 || \
       ! ls "$DIST"/gpd-win-mini-ec-kmod-common-*.rpm >/dev/null 2>&1; then
        echo "== Building akmod RPMs first =="
        "$HERE/build-akmod.sh"
    fi
fi

echo "== 1/3: Checking /etc/pki/akmods Secure Boot signing key =="
AKMOD_PRIV="/etc/pki/akmods/private/private_key.priv"
AKMOD_PUB="/etc/pki/akmods/certs/public_key.der"
LEGACY_PRIV="$HOME/gpd-kbd-hack/mok/MOK.priv"
LEGACY_PUB="$HOME/gpd-kbd-hack/mok/MOK.der"

if [[ -f "$AKMOD_PRIV" && -f "$AKMOD_PUB" ]]; then
    echo "Using existing akmods MOK keypair in /etc/pki/akmods/."
elif [[ -f "$LEGACY_PRIV" && -f "$LEGACY_PUB" ]]; then
    echo "Migrating your already-enrolled MOK keypair into /etc/pki/akmods/ (no re-enrollment needed)..."
    sudo install -d -m 0755 /etc/pki/akmods
    sudo install -d -m 0750 /etc/pki/akmods/certs /etc/pki/akmods/private
    sudo install -m 0644 "$LEGACY_PUB" "$AKMOD_PUB"
    sudo install -m 0640 "$LEGACY_PRIV" "$AKMOD_PRIV"
    if getent group akmods >/dev/null 2>&1; then
        sudo chgrp akmods /etc/pki/akmods/certs /etc/pki/akmods/private "$AKMOD_PRIV"
    fi
    sudo restorecon -Rv /etc/pki/akmods 2>/dev/null || true
else
    echo "WARNING: No signing key found in /etc/pki/akmods/."
    echo "If Secure Boot is enabled, generate and enroll one after layering:"
    echo "  sudo kmodgenca -a && sudo mokutil --import /etc/pki/akmods/certs/public_key.der"
fi

echo "== 2/3: Cleaning up temporary manual systemd unit (if present) =="
if [[ -f /etc/systemd/system/gpd-win-mini-ec.service ]]; then
    sudo systemctl disable gpd-win-mini-ec.service || true
    sudo rm -f /etc/systemd/system/gpd-win-mini-ec.service
    sudo systemctl daemon-reload
fi
if [[ -f /etc/modprobe.d/gpd-win-mini-ec.conf ]]; then
    sudo rm -f /etc/modprobe.d/gpd-win-mini-ec.conf
fi
if [[ -d /var/lib/gpd-win-mini-ec ]]; then
    sudo rm -rf /var/lib/gpd-win-mini-ec
    sudo semanage fcontext -d '/var/lib/gpd-win-mini-ec(/.*)?' 2>/dev/null || true
fi

echo "== 3/3: Layering akmod-gpd-win-mini-ec via rpm-ostree ($MODE) =="
if [[ "$MODE" == "--local" ]]; then
    sudo rpm-ostree install \
        "$DIST"/gpd-win-mini-ec-kmod-common-*.rpm \
        "$DIST"/akmod-gpd-win-mini-ec-*.rpm
else
    VER="$(rpm -E %fedora)"
    sudo curl -fsSL \
        "https://copr.fedorainfracloud.org/coprs/stevenrce0/gpd-win-mini-ec/repo/fedora-${VER}/stevenrce0-gpd-win-mini-ec-fedora-${VER}.repo" \
        -o /etc/yum.repos.d/_copr:copr.fedorainfracloud.org:stevenrce0:gpd-win-mini-ec.repo
    sudo rpm-ostree install akmod-gpd-win-mini-ec
fi

echo
echo "Done! Reboot to activate the new Silverblue deployment:"
echo "  systemctl reboot"
