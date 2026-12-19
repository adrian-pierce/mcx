#!/bin/sh
# busybox-mkinitcpio.sh

set -eu

NOCONFIRM=0
for arg in "$@"; do
    case "$arg" in
        --noconfirm|-y) NOCONFIRM=1 ;;
    esac
done

if [ "$NOCONFIRM" != "1" ]; then
    printf "Continue? [y/N]: "
    read -r ans || ans=""
    case "$ans" in
        [Yy]|[Yy][Ee][Ss]) ;;
        *) echo "INFO: Aborted" >&2; exit 1 ;;
    esac
fi

cd "$SRCDIR"
curl -LfsS -o "busybox-1.36.1.tar.bz2" "https://busybox.net/downloads/busybox-1.36.1.tar.bz2"
echo "b8cc24c9574d809e7279c3be349795c5d5ceb6fdf19ca709f80cde50e47de314  busybox-1.36.1.tar.bz2" | sha256sum -c -
tar --no-same-owner -xf "busybox-1.36.1.tar.bz2"

cd "busybox-1.36.1"
make defconfig

sed -i 's/^CONFIG_TC=y$/# CONFIG_TC is not set/' .config
make -j"$(nproc)"

install -Dm755 busybox "$PKGDIR/usr/lib/initcpio/busybox"

cat > "$PKGDIR/metadata.toml" <<'EOF'
name = "busybox-mkinitcpio"
version = "1.36.1"
release = 1
description = "Busybox for mkinicpio"
license = "GPL-2.0-only"
dependencies = ["glibc"]
conflicts = []
EOF
