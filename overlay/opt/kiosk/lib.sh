# 共通関数
CONF=/etc/kiosk/kiosk.conf
export PATH=/usr/sbin:/usr/bin:/sbin:/bin

# conf キー [既定値] : kiosk.conf から値を取り出す。ファイルは実行せず文字列として読むだけ
conf() {
	local v
	v=$(sed -n "s/^[[:space:]]*$1[[:space:]]*=[[:space:]]*//p" "$CONF" 2>/dev/null | tail -n 1 | sed 's/[[:space:]]*$//; s/^"\(.*\)"$/\1/')
	[ -n "$v" ] && printf '%s' "$v" || printf '%s' "$2"
}
# 数値の設定。数字以外なら既定値
confnum() {
	local v
	v=$(conf "$1" "$2")
	case $v in ''|*[!0-9]*) v=$2 ;; esac
	printf '%s' "$v"
}
json() { printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g'; }
log() { echo "$(date '+%F %T') $*" >> /var/log/kiosk.log; }
killuser() { ps -o pid,user | awk '$2=="kiosk"{print $1}' | xargs -r kill -$1 2>/dev/null; }
has_net() { route -n 2>/dev/null | grep -q '^0\.0\.0\.0'; }
# 起動したドライブを /mnt/kiosk で使えるようにする: usb_mount ro|rw
# 通常はシステム自体がそこから動いているので、同じ物を見せるだけ。COPY_TO_RAM=yes で抜いてあるときは探し直す
# 起動ドライブの書き込みを許す/やめる。更新と設定の保存が重なっても、最後の人がやめるまで許したままにする
media_rw() { mkdir -p /run/rw-users; : > /run/rw-users/$$; mount -o remount,rw /run/media; }
media_ro() { rm -f /run/rw-users/$$; sync; [ -n "$(ls /run/rw-users)" ] || mount -o remount,ro /run/media; }
is_boot() { [ -d "/mnt/kiosk/kiosk/$(cat /run/bootver)" ]; }
usb_mount() {
	local d
	mkdir -p /mnt/kiosk
	if [ ! -e /run/in-ram ]; then
		# 先に書き込みを許してからつなぐ (後から許しても、つないだ側は読み取り専用のまま)
		if [ "$1" = rw ]; then media_rw || { media_ro; return 1; }; fi
		mount --bind /run/media /mnt/kiosk && is_boot && return 0
		usb_umount; return 1
	fi
	for d in $(cat /run/bootdev) $(ls /sys/class/block); do
		[ -b "/dev/$d" ] && mount -t vfat -o "$1,umask=077,iocharset=utf8" "/dev/$d" /mnt/kiosk 2>/dev/null || continue
		is_boot && return 0
		umount /mnt/kiosk
	done
	return 1
}
usb_umount() {
	sync; umount /mnt/kiosk || return 1
	[ -e /run/in-ram ] || [ ! -e /run/rw-users/$$ ] || media_ro
}
find_wlan() {
	local d
	for d in /sys/class/net/*; do
		if [ -d "$d/wireless" ] || [ -d "$d/phy80211" ]; then echo "${d##*/}"; return 0; fi
	done
	return 1
}
# Wi-Fi 機器を最大 10 秒待つ。戻り値 2 = 機器なし
load_wifi() {
	local n=0
	while [ $n -lt 20 ]; do find_wlan > /dev/null && return 0; n=$((n+1)); usleep 500000; done
	return 2
}
