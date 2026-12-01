#!/bin/sh
# Adapt the Thingino rootfs for the NurseCall device.
# Usage: rootfs-fixup.sh <target_dir> <package_files_dir> <setup_ap_psk>
set -eu

TARGET="$1"
FILES="$2"
PSK="$3"

WWW="$TARGET/var/www"
PORTAL="$TARGET/var/www-portal"
S38="$TARGET/etc/init.d/S38wpa_supplicant"
BTN="$TARGET/etc/thingino-button.conf"

install_ui() {
	dir="$1"
	mkdir -p "$dir/x" "$dir/a"
	install -m 0644 "$FILES/www/index.html" "$dir/index.html"
	for cgi in nc.cgi portal.cgi legacy-url-recovery.cgi; do
		install -m 0755 "$FILES/www/x/$cgi" "$dir/x/$cgi"
	done
}

api_cgi=""
if [ -f "$PORTAL/x/api.cgi" ]; then
	api_cgi="$(mktemp)"
	cp "$PORTAL/x/api.cgi" "$api_cgi"
fi

rm -rf "$WWW" "$PORTAL"
install_ui "$WWW"
install_ui "$PORTAL"
if [ -n "$api_cgi" ]; then
	install -m 0755 "$api_cgi" "$WWW/x/api.cgi"
	install -m 0755 "$api_cgi" "$PORTAL/x/api.cgi"
	rm -f "$api_cgi"
fi

if [ -f "$S38" ]; then
	sed -i 's/ssid="THINGINO-\${last_two}"/ssid="NC-MANAGER"/' "$S38"
	sed -i "s|^if ! grep -q 'ssid=' \$CONFIG >/dev/null; then|if [ -f /run/nc_force_portal ]; then\n\tmode=\"portal\"\nelif ! grep -q 'ssid=' \$CONFIG >/dev/null; then|" "$S38"
	if [ -n "$PSK" ]; then
		sed -i "s|^\([[:space:]]*\)key_mgmt=NONE\$|\1key_mgmt=WPA-PSK\n\1proto=RSN\n\1pairwise=CCMP\n\1group=CCMP\n\1psk=\"$PSK\"|" "$S38"
	fi
	grep -q 'ssid="NC-MANAGER"' "$S38" || { echo "rootfs-fixup: portal SSID not patched" >&2; exit 1; }
	grep -q 'nc_force_portal' "$S38" || { echo "rootfs-fixup: forced portal hook not patched" >&2; exit 1; }
fi

# Web UI only in the setup AP
WEBINIT="$TARGET/etc/init.d/S60uhttpd"
if [ -f "$WEBINIT" ]; then
	sed -i 's|^start() {$|start() {\n\t[ -f /run/portal_mode ] \|\| return 0|' "$WEBINIT"
	grep -q '/run/portal_mode ] || return 0' "$WEBINIT" || { echo "rootfs-fixup: uhttpd gate not patched" >&2; exit 1; }
fi

if [ -f "$BTN" ]; then
	sed -i '/^KEY_ENTER /d' "$BTN"
	printf '\n## NurseCall\nKEY_ENTER TIMED 0.1 /usr/sbin/nc-button key\nKEY_ENTER TIMED 10 /usr/sbin/nc-button ap\n' >>"$BTN"
fi

[ -f "$TARGET/etc/nursecall.conf" ] || install -m 0600 "$FILES/nursecall.conf" "$TARGET/etc/nursecall.conf"

# Fixed root password (r00t) and no forced change on first login
ROOT_HASH='$6$nursecal$nSQKcFXmuJFkRufTPLdtmAJMT0oWbOe13OmW2Qc3BohkE8JjYHYmaW7yAaV1ys/x5xDnGhsXdtYDVBjYhrFZN.'
if [ -f "$TARGET/etc/shadow" ]; then
	sed -i "s|^root:[^:]*:|root:$ROOT_HASH:|" "$TARGET/etc/shadow"
	grep -q "^root:$ROOT_HASH:" "$TARGET/etc/shadow" || { echo "rootfs-fixup: root password not set" >&2; exit 1; }
fi
rm -f "$TARGET/etc/profile.d/chpasswd"
