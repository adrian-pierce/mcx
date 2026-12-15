#!/bin/sh
# runit.sh

set -eu

NOCONFIRM=0
for arg in "$@"; do
    case "$arg" in
        --noconfirm|-y) NOCONFIRM=1 ;;
    esac
done

if [ "$NOCONFIRM" != "1" ]; then
    echo "IMPORTANT: Make sure build and runtime dependencies for runit is present."
    printf "Continue? [y/N]: "
    read -r ans || ans=""
    case "$ans" in
        [Yy]|[Yy][Ee][Ss]) ;;
        *) echo "INFO: Aborted" >&2; exit 1 ;;
    esac
fi

cd "$SRCDIR"

curl -LfsS -o "runit-2.3.1.tar.gz" "https://smarden.org/runit/runit-2.3.1.tar.gz"
echo "634f23c8c4d1d440043be0fe928ddf904626289e97bfe7c5826e93aaf2cc6fe9  runit-2.3.1.tar.gz" | sha256sum -c -

tar -xf "runit-2.3.1.tar.gz"
cd "admin/runit-2.3.1"

printf '%s\n' 'gcc -O3 -Wall -D_GNU_SOURCE' > src/conf-cc
printf '%s\n' 'gcc -s' > src/conf-ld

if ! printf 'int main(void){return 0;}\n' | gcc -static -x c - -o static-test 2>/dev/null; then
    echo "static linking unavailable; removing -static from src/Makefile" >&2
    sed -i 's/-static//g' src/Makefile
fi

rm -f static-test

package/compile
install -d "$PKGDIR/sbin" "$PKGDIR/usr/bin" "$PKGDIR/usr/share/man/man8"

for f in runit runit-init; do
    install -m 0755 "command/$f" "$PKGDIR/sbin/"
done
for f in chpst runsv runsvchdir runsvdir sv svlogd utmpset; do
    install -m 0755 "command/$f" "$PKGDIR/usr/bin/"
done

cat > "$PKGDIR/sbin/runsvdir-start" <<'EOF'
#!/bin/sh
exec runsvdir -P /var/service
EOF

chmod 0755 "$PKGDIR/sbin/runsvdir-start"

for page in man/*.8; do
    install -m 0644 "$page" "$PKGDIR/usr/share/man/man8/"
done

cat > "$PKGDIR/metadata.toml" <<EOF
name = "runit"
version = "2.3.1"
release = 1
description = "A UNIX init scheme with service supervision"
license = "BSD-3-Clause"
dependencies = []
conflicts = []

pre-remove = """
case "$(cat /proc/1/comm 2>/dev/null)" in
    runit-init) exit 1 ;;
esac
"""
EOF
