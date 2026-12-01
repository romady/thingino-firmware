#!/bin/sh

CONF=/etc/nursecall.conf
STATE=/run/sip_call.state
CTL=/run/sip_call.ctl

json_str() {
	printf '"%s"' "$(printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g' | tr -d '\000-\037')"
}

reply() {
	printf 'Content-Type: application/json\r\nCache-Control: no-store\r\n\r\n%s\n' "$1"
	exit 0
}

fail() {
	reply "{\"ok\":false,\"error\":$(json_str "$1")}"
}

urldecode() {
	printf '%b' "$(printf '%s' "$1" | sed 's/+/ /g; s/%\([0-9A-Fa-f][0-9A-Fa-f]\)/\\x\1/g')"
}

form_get() {
	printf '%s' "$BODY" | tr '&' '\n' | sed -n "s/^$1=//p" | head -n 1 | {
		read -r v
		urldecode "$v"
	}
}

state_get() {
	[ -r "$STATE" ] && sed -n "s/^$1=//p" "$STATE" | head -n 1
}

is_uint() {
	case "$1" in '' | *[!0-9]*) return 1 ;; esac
	[ "$1" -ge "$2" ] && [ "$1" -le "$3" ]
}

is_int() {
	v="$1"
	case "$v" in -*) v="${v#-}" ;; esac
	case "$v" in '' | *[!0-9]*) return 1 ;; esac
	[ "$1" -ge "$2" ] && [ "$1" -le "$3" ]
}

quote() {
	printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

load_conf() {
	SIP_SERVER='' SIP_USER='' SIP_PASS='' SIP_DIAL='' CODEC='g722' WIFI_SSID='' WIFI_PASS=''
	SPK_GAIN=31 SPK_VOL=60 MIC_VOL=70 MIC_GAIN=25 AEC_MODE=2 NS_LEVEL=1
	MQTT_PORT=11883 KEY_ACTION=call IN_CALL='' IN_DARURAT='' IN_INFUS='' IN_RESPON='' LED_RED='' LED_YELLOW='' LED_ACTIVE=1
	# shellcheck source=/dev/null
	[ -r "$CONF" ] && . "$CONF"
}

save_conf() {
	tmp="$CONF.tmp"
	{
		for k in SIP_SERVER SIP_USER SIP_PASS SIP_DIAL CODEC SPK_GAIN SPK_VOL MIC_VOL MIC_GAIN AEC_MODE NS_LEVEL \
			MQTT_PORT KEY_ACTION IN_CALL IN_DARURAT IN_INFUS IN_RESPON LED_RED LED_YELLOW LED_ACTIVE WIFI_SSID WIFI_PASS; do
			eval "v=\$$k"
			printf '%s=%s\n' "$k" "$(quote "$v")"
		done
	} >"$tmp" && mv "$tmp" "$CONF"
}

restart_service() {
	(/etc/init.d/S95nursecall restart >/dev/null 2>&1 && /etc/init.d/S97nc-io restart >/dev/null 2>&1 &)
}

set_host() {
	echo "$1" >/etc/hostname
	if grep -q '^127.0.1.1' /etc/hosts; then
		sed -i "s/^127.0.1.1.*/127.0.1.1\t$1/" /etc/hosts
	else
		printf '127.0.1.1\t%s\n' "$1" >>/etc/hosts
	fi
	ifc=/etc/network/interfaces.d/wlan0
	if [ -f "$ifc" ]; then
		sed -i '/^[[:space:]]*hostname[[:space:]]/d' "$ifc"
		printf '   hostname %s\n' "$1" >>"$ifc"
	fi
	hostname "$1"
}

saved_ssid() {
	sed -n 's/^[[:space:]]*ssid="\(.*\)"$/\1/p' /etc/wpa_supplicant.conf 2>/dev/null | head -n 1
}

status() {
	load_conf
	ip4="$(ip -4 addr show wlan0 2>/dev/null | sed -n 's/.*inet \([0-9.]*\).*/\1/p' | head -n 1)"
	mode=client
	[ -f /run/portal_mode ] && mode=setup
	saved="$(saved_ssid)"
	[ -n "$saved" ] || saved="$WIFI_SSID"
	pass=""
	[ "$saved" = "$WIFI_SSID" ] && pass="$WIFI_PASS"
	. /etc/os-release 2>/dev/null
	soc="$(soc -m 2>/dev/null)"
	cpu="$(sed -n 's/^cpu model[[:space:]]*:[[:space:]]*//p' /proc/cpuinfo | head -n 1)"
	mhz="$(sed -n 's/^BogoMIPS[[:space:]]*:[[:space:]]*//p' /proc/cpuinfo | head -n 1)"
	load="$(cut -d' ' -f1 /proc/loadavg)"
	memt="$(awk '/^MemTotal/{print int($2/1024)}' /proc/meminfo)"
	mema="$(awk '/^MemAvailable/{print int($2/1024)}' /proc/meminfo)"
	mac="$(cat /sys/class/net/wlan0/address 2>/dev/null)"
	up="$(cut -d. -f1 /proc/uptime)"
	temp=""
	for z in /sys/class/thermal/thermal_zone*/temp; do
		[ -r "$z" ] && read -r t <"$z" && [ -n "$t" ] && temp=$(((t + 500) / 1000)) && break
	done
	reply "{\"ok\":true,
\"wifi\":{\"mode\":$(json_str "$mode"),\"saved\":$(json_str "$saved"),\"pass\":$(json_str "$pass"),\"ip\":$(json_str "$ip4"),\"mac\":$(json_str "$mac")},
\"sys\":{\"hostname\":$(json_str "$(hostname)"),\"version\":$(json_str "$IMAGE_ID"),\"build\":$(json_str "$BUILD_ID"),\"time\":$(json_str "$BUILD_TIME"),
\"soc\":$(json_str "$soc"),\"cpu\":$(json_str "$cpu"),\"bogomips\":$(json_str "$mhz"),\"load\":$(json_str "$load"),\"temp\":$(json_str "$temp"),\"mem_total\":$(json_str "$memt"),\"mem_avail\":$(json_str "$mema"),\"uptime\":$(json_str "$up")},
\"cfg\":{\"SIP_SERVER\":$(json_str "$SIP_SERVER"),\"SIP_USER\":$(json_str "$SIP_USER"),
\"CODEC\":$(json_str "$CODEC"),\"SPK_GAIN\":$(json_str "$SPK_GAIN"),\"SPK_VOL\":$(json_str "$SPK_VOL"),
\"MIC_VOL\":$(json_str "$MIC_VOL"),\"MIC_GAIN\":$(json_str "$MIC_GAIN"),\"AEC_MODE\":$(json_str "$AEC_MODE"),
\"NS_LEVEL\":$(json_str "$NS_LEVEL")}}"
}

if [ "$REQUEST_METHOD" != "POST" ]; then
	status
fi

len="${CONTENT_LENGTH:-0}"
is_uint "$len" 0 8192 || fail "Request too large"
BODY="$(head -c "$len")"
action="$(form_get a)"

case "$action" in
	call | hangup)
		[ -p "$CTL" ] || fail "VoIP service is not running"
		echo "$action" >"$CTL"
		reply '{"ok":true}'
		;;
esac

case "$action" in
	mixer)
		load_conf
		SPK_GAIN="$(form_get SPK_GAIN)"
		SPK_VOL="$(form_get SPK_VOL)"
		MIC_VOL="$(form_get MIC_VOL)"
		MIC_GAIN="$(form_get MIC_GAIN)"
		AEC_MODE="$(form_get AEC_MODE)"
		NS_LEVEL="$(form_get NS_LEVEL)"
		CODEC="$(form_get CODEC)"
		case "$CODEC" in g722 | pcmu) ;; *) fail "Codec tidak valid" ;; esac
		is_uint "$SPK_GAIN" 0 31 || fail "Speaker gain must be 0-31"
		is_uint "$SPK_VOL" 0 120 || fail "Speaker volume must be 0-120"
		is_uint "$MIC_VOL" 0 120 || fail "Mic volume must be 0-120"
		is_uint "$MIC_GAIN" 0 31 || fail "Mic gain must be 0-31"
		is_uint "$AEC_MODE" 0 2 || fail "Echo mode must be 0-2"
		is_int "$NS_LEVEL" -1 3 || fail "Noise suppression must be -1..3"
		save_conf
		restart_service
		reply '{"ok":true}'
		;;
	wifi)
		ssid="$(form_get ssid)"
		pass="$(form_get pass)"
		srv="$(form_get server)"
		room="$(form_get room)"
		[ -n "$ssid" ] || fail "Pilih atau ketik nama jaringan"
		keep=0
		if [ -z "$pass" ] && [ "$ssid" = "$(saved_ssid)" ] && grep -q 'psk=' /etc/wpa_supplicant.conf 2>/dev/null; then
			keep=1
		else
			[ "${#pass}" -ge 8 ] || fail "Password Wi-Fi minimal 8 karakter"
		fi
		printf '%s' "$srv" | grep -qE '^[A-Za-z0-9.-]{1,64}$' || fail "IP server tidak valid"
		printf '%s' "$room" | grep -qE '^[0-9]{1,6}$' || fail "ID kamar harus angka"
		load_conf
		SIP_SERVER="$srv"
		SIP_USER="$room"
		SIP_PASS="$room"
		SIP_DIAL=100
		if [ "$keep" = 0 ]; then
			wlan configure "$ssid" "$pass" >/dev/null 2>&1 || fail "Gagal menyimpan Wi-Fi"
			WIFI_SSID="$ssid"
			WIFI_PASS="$pass"
		fi
		save_conf
		set_host "nc-manager-$room"
		(sleep 2 && reboot) >/dev/null 2>&1 &
		reply '{"ok":true,"reboot":true}'
		;;
	reboot)
		(sleep 1 && reboot) >/dev/null 2>&1 &
		reply '{"ok":true,"reboot":true}'
		;;
	*)
		fail "Unknown action"
		;;
esac
