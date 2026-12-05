#!/bin/sh
set -eu

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
registry_root="$HOME/.var/app/org.kde.kstars/data/rdk-indi"
driver=indi_frelit_d5100_main
payload=vcmos_d5100_main_raw14.bin

if [ ! -x "$registry_root/host-libs/ld-linux-aarch64.so.1" ] ||
   [ ! -r "$registry_root/host-libs/libindidriver.so.2" ] ||
   [ ! -d "$registry_root/registry" ]; then
    printf '%s\n' 'The RDK X5 KStars Flatpak INDI registry and host libraries are required.' >&2
    exit 1
fi
if [ ! -x "$source_dir/$driver" ] || [ ! -r "$source_dir/$payload" ]; then
    printf '%s\n' 'Build the full-frame driver with make -C indi main first.' >&2
    exit 1
fi

install -D -m 0755 "$source_dir/$driver" "$registry_root/libexec/$driver"
install -D -m 0644 "$source_dir/$payload" "$registry_root/libexec/frelit-d5100-main/$payload"

launcher=$(mktemp "$registry_root/bin/$driver.XXXXXX")
manifest=$(mktemp "$registry_root/registry/$driver.XXXXXX")
trap 'rm -f "$launcher" "$manifest"' EXIT
cat > "$launcher" <<'LAUNCHER'
#!/bin/sh
set -eu
base=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
export FRELIT_PAYLOAD="${FRELIT_PAYLOAD:-$base/libexec/frelit-d5100-main/vcmos_d5100_main_raw14.bin}"
exec "$base/host-libs/ld-linux-aarch64.so.1" --inhibit-cache \
    --library-path "$base/host-libs" "$base/libexec/indi_frelit_d5100_main" "$@"
LAUNCHER
sed 's|>indi_frelit_d5100_main</driver>|>/../../var/data/rdk-indi/bin/indi_frelit_d5100_main</driver>|' \
    "$source_dir/$driver.xml" > "$manifest"
chmod 0755 "$launcher"
chmod 0644 "$manifest"
mv -f "$launcher" "$registry_root/bin/$driver"
mv -f "$manifest" "$registry_root/registry/$driver.xml"
printf '%s\n' 'Installed FReLIT D5100 Full Frame in the KStars Flatpak INDI registry.'
