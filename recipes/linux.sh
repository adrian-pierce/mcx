#!/bin/sh
# linux.sh

set -eu

NOCONFIRM="${MCX_NOCONFIRM:-0}"
for arg in "$@"; do
    case "$arg" in
        --noconfirm) NOCONFIRM=1 ;;
    esac
done

if [ "$NOCONFIRM" != "1" ]; then
    echo "IMPORTANT: Make sure these binaries are present: gcc make ld objcopy ar bc flex bison perl pahole depmod xz zstd nproc rustc bindgen curl tar"
    echo "IMPORTANT: Make sure these libraries are present: libssl libelf zlib1g"
    printf "Continue? [y/N]: "
    read -r ans || ans=""
    case "$ans" in
        [Yy]|[Yy][Ee][Ss]) ;;
        *) echo "INFO: Aborted" >&2; exit 1 ;;
    esac
fi

cd "$SRCDIR"

curl -LfsS -o linux.tar.xz https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.3.8.tar.xz
tar -xf linux.tar.xz
cd linux-7.3.8

curl -LfsS -o .config https://raw.githubusercontent.com/adrian-pierce/mcxPackages/misc/linux_config.x86_64

make olddefconfig
make -j"$(nproc)"

install -Dm644 .config "$PKGDIR/boot/config-7.3.8"

make INSTALL_MOD_PATH="$PKGDIR" INSTALL_MOD_STRIP=1 modules_install
rm -f "$PKGDIR"/lib/modules/*/build "$PKGDIR"/lib/modules/*/source
make INSTALL_PATH="$PKGDIR/boot" install

cat > "$PKGDIR/metadata.toml" <<'EOF'
name = "linux"
version = "7.3.8"
release = 1
description = "The Linux kernel image and modules"
license = "GPL-2.0-only"
dependencies = ["kmod"]
conflicts = []

pre-install = """
"""

post-install = """
"""

pre-remove = """
"""

post-remove = """
"""
EOF
