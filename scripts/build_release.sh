#!/bin/bash
# Build the hardware NAT package for an official OpenWrt release.
# Usage: build_release.sh WORK_DIR RELEASE        e.g. build_release.sh work 25.12.7
# Result in WORK_DIR/RELEASE/release: the package, the fixed fw4.uc and notes.md
# Needs the tools for a kernel build, zstd and unsquashfs.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd); rel=$2; mkdir -p "$1/$rel/dl"; cd "$1/$rel"
url=https://downloads.openwrt.org/releases/$rel/targets/ath79/generic
curl -fsSL --retry 3 -o dl/sums "$url/sha256sums"
name() { sed -n "s/^[0-9a-f]* \*\($1\)$/\1/p" dl/sums; }
want() { grep -F "*$1" dl/sums | cut -d' ' -f1; }
sdk=$(name 'openwrt-sdk-.*zst') image=$(name '.*archer-c7-v5-squashfs-sysupgrade.bin')
for f in "$sdk" "$image"; do
	[ -s "dl/$f" ] || curl -fsSL --retry 3 -o "dl/$f" "$url/$f" &
done; wait
for f in "$sdk" "$image"; do [ "$(want "$f")" = "$(sha256sum <"dl/$f" | cut -d' ' -f1)" ] || { echo "wrong checksum: $f" >&2; exit 1; }; done

# the package, with the SDK of the release
rm -rf sdk; mkdir sdk; tar --zstd -xf "dl/$sdk" -C sdk --strip-components=1
p=sdk/package/qca8337-hnat; mkdir -p $p/src; cp "$here/firmware/qca8337-hnat/Makefile" $p/
"$here/scripts/extract_core.py" "$here"/patches/0001-*.patch $p/src; rm $p/src/ar8327_hnat_sim.h
cp "$here/module/Makefile" "$here/module/hnat_loader.c" $p/src/
( cd sdk && make defconfig && make package/qca8337-hnat/compile V=s ) >sdk.log 2>&1 || { tail -20 sdk.log >&2; exit 1; }
apk=$(ls sdk/bin/targets/ath79/generic/packages/kmod-qca8337-hnat-*.apk)

# the official image: take fw4.uc from it, then try the installation in a copy
python3 -I - "dl/$image" root.sqfs <<'PY'
import sys
d = open(sys.argv[1], "rb").read()
open(sys.argv[2], "wb").write(d[d.index(b"hsqs"):])
PY
rm -rf root; PATH=$PATH:/usr/sbin unsquashfs -q -n -d root root.sqfs >/dev/null 2>&1 || :	# device nodes need root
rm -rf files; mkdir -p files/usr/share/ucode; fw4=files/usr/share/ucode/fw4.uc
if sed -n '/^function resolve_lower_devices/,/^}/p' root/usr/share/ucode/fw4.uc | grep -q uevent; then
	fw4=	# later versions of firewall4 have the fix
else
	cp root/usr/share/ucode/fw4.uc $fw4
	patch -s --no-backup-if-mismatch -d files -p1 <"$here/firmware/fw4-offload-device.patch"
fi
sdk/staging_dir/host/bin/apk add --root "$PWD/root" --keys-dir "$PWD/root/etc/apk/keys" --no-network \
	--repositories-file /dev/null --allow-untrusted --usermode --no-scripts "$apk"
ko=$(ls root/lib/modules/*/qca8337_hnat.ko)
k=$(ls -d sdk/build_dir/target-*/linux-*_*/linux-[0-9]*); nm=$(ls sdk/staging_dir/toolchain-*/bin/mips-openwrt-linux-musl-nm)
$nm -u "$ko" | awk 'NR == FNR { have[$2] = $3; next } have[$2] != "vmlinux" { print "not in the kernel: " $2; bad = 1 } END { exit bad }' "$k/Module.symvers" -
echo "$(strings "$ko" | grep ^vermagic), $($nm -u "$ko" | wc -l) kernel functions found"

# shellcheck disable=SC2086
rm -rf release; mkdir release; cp "$apk" $fw4 release/; a=$(basename "$apk"); kernel=${ko#root/lib/modules/}
{
	echo "For OpenWrt $rel (kernel ${kernel%%/*}) on ath79/generic, doesn't load on other versions. Tested devices are listed in the README."; echo
	echo "Wired LAN/WAN traffic and Wi-Fi downloads are translated by the switch, Wi-Fi uploads are not."; echo
	echo '```'
	echo "scp -O $a ${fw4:+fw4.uc }root@192.168.1.1:/tmp/"
	echo "ssh root@192.168.1.1"
	echo "apk add --allow-untrusted /tmp/$a"
	[ -z "$fw4" ] || echo "cp /tmp/fw4.uc /usr/share/ucode/fw4.uc"
	echo "reboot"; echo '```'; echo
	echo "Then set Flow offloading type to Hardware flow offloading under Network > Firewall."; echo
	echo "Built automatically, not tested on a router first."; echo
	echo '```'; ( cd release && sha256sum -- "$a" ${fw4:+fw4.uc} ); echo '```'
} >notes.md
mv notes.md release/; cat release/notes.md
rm -rf root root.sqfs
