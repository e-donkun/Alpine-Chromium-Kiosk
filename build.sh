#!/bin/bash
# Alpine Linux のブラウザキオスクを作る。x86_64 の Linux 上で root で実行する。
# 必要: curl gpgv tar xz squashfs-tools zstd kmod cpio pax-utils python3
#   WORK=作業場所 OUT=出力先 ./build.sh
#   ISO=1 を付けると、ISO イメージも作る (ほかに必要: xorriso mtools dosfstools)
#   SOURCES=1 を付けると、GPL などの部品のソースも出力先に集める (リリースに添付する。約 2GB)
set -euo pipefail
cd "$(dirname "$0")"; here=$PWD
for c in curl gpgv xz mksquashfs zstd modinfo depmod cpio scanelf python3 ${ISO:+xorriso mcopy mkfs.fat}; do command -v $c >/dev/null || { echo "コマンドがありません: $c" >&2; exit 1; }; done
export W=${WORK:-$here/work}; Z=${OUT:-$here/dist}; mkdir -p "$W/cache" "$Z"; W=$(cd "$W" && pwd); Z=$(cd "$Z" && pwd)
exec 8> "$W/lock"; flock -n 8 || { echo "この作業場所では別のビルドが動いています" >&2; exit 1; }
export REL=${REL:-v3.25} CACHE=$W/cache APK=$W/apk.static ASSETS=$W/assets ID=${ID:-$(date +%Y%m%d)}; M=${MIRROR:-https://dl-cdn.alpinelinux.org/alpine}
SERIF_URL=https://raw.githubusercontent.com/notofonts/noto-cjk/Serif2.003/Serif/SubsetOTF/JP/NotoSerifJP-Regular.otf
SERIF_SUM=2c9a12dbd4f2408c4610c7ee84a108b62d7236c3775baed618c64d9cb44b2f04
if [[ ! -x $APK ]]; then
  v=$(curl -fsS "$M/$REL/main/x86_64/APKINDEX.tar.gz" | tar xzO APKINDEX 2>/dev/null | awk -F: '/^P:/{p=$2}/^V:/{if(p=="apk-tools-static")print $2}')
  curl -fsS "$M/$REL/main/x86_64/apk-tools-static-$v.apk" | tar xzO sbin/apk.static 2>/dev/null > "$APK.new"; chmod +x "$APK.new"; mv "$APK.new" "$APK"
fi
[[ -f $W/serif.otf ]] || curl -fsS -o "$W/serif.otf" "$SERIF_URL"
echo "$SERIF_SUM  $W/serif.otf" | sha256sum -c --quiet
apk() { "$APK" --arch x86_64 --keys-dir "$here/make/keys" --cache-dir "$CACHE" --initdb -X "$M/$REL/main" -X "$M/$REL/community" "$@" > "$W/apk0.log" 2>&1 || { tail "$W/apk0.log"; return 1; }; }
D=$W/dev; [[ -f $D/usr/include/gtk-3.0/gtk/gtk.h ]] || { mkdir -p "$D"; apk --root "$D" add alpine-base gcc musl-dev pkgconf gtk+3.0-dev; }
[[ -f $D/usr/lib/libpng.a ]] || apk --root "$D" add libpng-static zlib-static linux-headers
apk --root "$D" add --upgrade ffmpeg-libavcodec ffmpeg-libavformat
make/make-stubs "$D" "$W/stubs"
cp src/*.c "$D/tmp/"
chroot "$D" /bin/sh -c 'cd /tmp && gcc -O2 -s -Wall -D_FORTIFY_SOURCE=2 -fstack-protector-strong -o kiosk-settings kiosk-settings.c $(pkg-config --cflags --libs gtk+-3.0) &&
  gcc -O2 -s -Wall -D_FORTIFY_SOURCE=2 -fstack-protector-strong -o kiosk-status kiosk-status.c $(pkg-config --cflags --libs gtk+-3.0) -lX11 -lm &&
  gcc -O2 -s -static -o splash-fb splash.c -lpng -lz -lm && gcc -O2 -s -DUSE_X -o splash-x splash.c -lpng -lX11'
rm -rf "$ASSETS"; mkdir -p "$ASSETS"; cp -r make/. overlay "$W/stubs" "$ASSETS/"; cp "$D"/tmp/{kiosk-settings,kiosk-status,splash-fb,splash-x} "$W/serif.otf" config/kiosk.conf "$ASSETS/"
X=$W/usb; rm -rf "$X"; mkdir -p "$X"/{EFI/BOOT,loader/entries,certs}
OUT=$X/kiosk/$ID ZLEVEL=${ZLEVEL:-22} make/make-system
# 起動プログラム。Microsoft が署名した shim が Debian の署名を確かめ、systemd-boot (grubx64.efi の名前で置く) を起動する
if [[ ! -f $W/efi/grubx64.efi ]]; then
  rm -rf "$W/efi" "$W/efi.d"; make/debian-get index "$W/efi.i" stable
  make/debian-get package "$W/efi.i" "$W/efi.d" shim-signed systemd-boot-efi-amd64-signed; mkdir "$W/efi"
  cp "$W/efi.d/usr/lib/shim/shimx64.efi.signed" "$W/efi/BOOTX64.EFI"; cp "$W/efi.d/usr/lib/systemd/boot/efi/systemd-bootx64.efi.signed" "$W/efi/grubx64.efi"
fi
# 部品のライセンス文を集める
{ echo "linux $(sed -n 's/^debian-kernel //p' "$W/packages")"; awk '$1=="systemd-boot-efi-amd64-signed"{print "systemd", $2; exit}' "$W"/efi.i/*/list; } > "$W/debian-sources"
make/licenses "$W/components" "$X/licenses" "$W" ${SOURCES:+--sources "$Z/sources"}; cp LICENSE "$X/licenses/LICENSE.txt"
cp "$W"/efi/{BOOTX64.EFI,grubx64.efi} "$X/EFI/BOOT/"; cp config/loader.conf "$X/loader/"
make/write-entries "$X" "$ID"
crlf() { sed 's/\r$//; s/$/\r/' "$1" > "$2"; }
crlf config/kiosk.conf "$X/kiosk.conf"; crlf config/certs-readme.txt "$X/certs/readme.txt"; crlf config/はじめにお読みください.txt "$X/はじめにお読みください.txt"
# zip コマンドは環境によって日本語のファイル名が化けるので、Python で作る
z=$Z/alpine-kiosk.zip; rm -f "$z"; ( cd "$X"; python3 -I -c 'import zipfile, pathlib, sys
with zipfile.ZipFile(sys.argv[1], "w", zipfile.ZIP_DEFLATED, compresslevel=1) as z:
    for f in sorted(pathlib.Path(".").rglob("*")): f.is_file() and z.write(f, f.as_posix())' "$z" ); ( cd "$Z"; sha256sum alpine-kiosk.zip > SHA256SUMS )
if [[ -n ${ISO:-} ]]; then make/make-iso "$X" "$Z/alpine-kiosk.iso" "$W"; ( cd "$Z"; sha256sum alpine-kiosk.iso >> SHA256SUMS ); fi
echo "完成: $z"; du -b "$X"/kiosk/$ID/* "$z" | awk '{printf "%8.1f MB %s\n",$1/1e6,$2}'
