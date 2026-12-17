#!/bin/sh
# linux-firmware.sh

set -eu

NOCONFIRM=0
for arg in "$@"; do
    case "$arg" in
        --noconfirm|-y) NOCONFIRM=1 ;;
    esac
done

if [ "$NOCONFIRM" != "1" ]; then
    echo "IMPORTANT: Make sure these binaries are present: git tar gzip curl"
    printf "Continue? [y/N]: "
    read -r ans || ans=""
    case "$ans" in
        [Yy]|[Yy][Ee][Ss]) ;;
        *) echo "INFO: Aborted" >&2; exit 1 ;;
    esac
fi

FIRMWARE_COMMIT="1dbd188c9fe73f17fb5666b0bcdfddd41379686d"

cd "$SRCDIR"
git init linux-firmware
cd linux-firmware
git remote add origin https://gitlab.com/kernel-firmware/linux-firmware.git
git fetch --depth 1 origin "$FIRMWARE_COMMIT"
git checkout FETCH_HEAD

VER=$(git log -1 --format=%cd --date=format:%Y%m%d)

rm -rf .git
make install DESTDIR="$PKGDIR"

cat > "$PKGDIR/metadata.toml" <<EOF
name = "linux-firmware"
version = "${VER}"
release = 1
description = "Linux kernel firmware files"
license = "LicenseRef-WHENCE"
dependencies = []
conflicts = []
EOF
