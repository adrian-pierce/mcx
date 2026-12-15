#!/bin/sh
# linux.sh

set -eu

NOCONFIRM=0
for arg in "$@"; do
    case "$arg" in
        --noconfirm|-y) NOCONFIRM=1 ;;
    esac
done

if [ "$NOCONFIRM" != "1" ]; then
    echo "IMPORTANT: Make sure build and runtime dependencies for Linux is present."
    printf "Continue? [y/N]: "
    read -r ans || ans=""
    case "$ans" in
        [Yy]|[Yy][Ee][Ss]) ;;
        *) echo "INFO: Aborted" >&2; exit 1 ;;
    esac
fi

cd "$SRCDIR"

curl -LfsS -o linux.tar.xz https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.3.8.tar.xz
echo "92e118f37ec9971bb20f91144cc5907fac4af7899f60109681ce2462e0e22eec  linux.tar.xz" | sha256sum -c -

tar -xf linux.tar.xz
cd linux-7.3.8

curl -LfsS -o .config https://raw.githubusercontent.com/adrian-pierce/mcx/main/configs/linux_config.x86_64
echo "8cd138e323903cbed284b44296e2c25905dc99eed8ecc85bf56fd5664e93b8fd  .config" | sha256sum -c -

make olddefconfig
make -j"$(nproc)"

install -Dm644 .config "$PKGDIR/boot/config-7.3.8"

make INSTALL_MOD_PATH="$PKGDIR" INSTALL_MOD_STRIP=1 modules_install
rm -f "$PKGDIR"/lib/modules/*/build "$PKGDIR"/lib/modules/*/source

install -Dm644 arch/x86/boot/bzImage "$PKGDIR/boot/vmlinuz-7.3.8"
install -Dm644 System.map "$PKGDIR/boot/System.map-7.3.8"

cat > "$PKGDIR/metadata.toml" <<'EOF'
name = "linux"
version = "7.3.8"
release = 1
description = "The Linux kernel image and modules"
license = "GPL-2.0-only"
dependencies = ["linux-firmware", "kmod", "mkinitcpio"]
conflicts = []

post-install = """
depmod -a 7.3.8
mkinitcpio -k 7.3.8 -g /boot/initramfs-7.3.8.img
"""

pre-remove = """
case "$(uname -r 2>/dev/null)" in
    7.3.8|7.3.8-*) exit 1 ;;
esac
"""

post-remove = """
rm -f /boot/initramfs-7.3.8.img
rm -rf /lib/modules/7.3.8
"""
EOF
