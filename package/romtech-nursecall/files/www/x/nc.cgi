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

check_auth() {
	pass="$(form_get auth)"
	[ -n "$pass" ] || fail "Password required"
	hash="$(sed -n 's/^root:\([^:]*\):.*/\1/p' /etc/shadow)"
	salt="$(printf '%s' "$hash" | cut -d'$' -f3)"
	case "$hash" in
	'$1$'*) m=md5 ;;
	'$5$'*) m=sha256 ;;
	*) m=sha512 ;;
	esac
	[ "$(mkpasswd -m "$m" -S "$salt" "$pass")" = "$hash" ] || fail "Wrong password"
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
	SIP_SERVER='' SIP_USER='' SIP_PASS='' SIP_DIAL='' CODEC='g722'
	SPK_GAIN=31 SPK_VOL=60 MIC_VOL=70 MIC_GAIN=25 AEC_MODE=2 NS_LEVEL=1
	MQTT_PORT=11883 KEY_ACTION=call IN_CALL='' IN_DARURAT='' IN_INFUS='' IN_RESPON='' LED_RED='' LED_YELLOW='' LED_ACTIVE=1
	# shellcheck source=/dev/null
	[ -r "$CONF" ] && . "$CONF"
}

save_conf() {
	tmp="$CONF.tmp"
	{
		for k in SIP_SERVER SIP_USER SIP_PASS SIP_DIAL CODEC SPK_GAIN SPK_VOL MIC_VOL MIC_GAIN AEC_MODE NS_LEVEL \
			MQTT_PORT KEY_ACTION IN_CALL IN_DARURAT IN_INFUS IN_RESPON LED_RED LED_YELLOW LED_ACTIVE; do
			eval "v=\$$k"
			printf '%s=%s\n' "$k" "$(quote "$v")"
		done
	} >"$tmp" && mv "$tmp" "$CONF"
}

restart_service() {
	(/etc/init.d/S95nursecall restart >/dev/null 2>&1 && /etc/init.d/S97nc-io restart >/dev/null 2>&1 &)
}

status() {
	load_conf
	ip4="$(ip -4 addr show wlan0 2>/dev/null | sed -n 's/.*inet \([0-9.]*\).*/\1/p' | head -n 1)"
	ssid="$(wpa_cli -i wlan0 status 2>/dev/null | sed -n 's/^ssid=//p' | head -n 1)"
	rssi="$(wpa_cli -i wlan0 signal_poll 2>/dev/null | sed -n 's/^RSSI=//p')"
	mode=client
	[ -f /run/portal_mode ] && mode=setup
	ver="$(sed -n 's/^IMAGE_ID=//p; s/^BUILD_ID=//p' /etc/os-release 2>/dev/null | tr '\n' ' ' | tr -d '"')"
	up="$(cut -d. -f1 /proc/uptime)"
	reply "{\"ok\":true,
\"registered\":$(json_str "$(state_get registered)"),
\"call\":$(json_str "$(state_get call)"),
\"codec\":$(json_str "$(state_get codec)"),
\"wifi\":{\"mode\":$(json_str "$mode"),\"ssid\":$(json_str "$ssid"),\"ip\":$(json_str "$ip4"),\"rssi\":$(json_str "$rssi")},
\"hostname\":$(json_str "$(hostname)"),\"version\":$(json_str "$ver"),\"uptime\":$(json_str "$up"),
\"cfg\":{\"SIP_SERVER\":$(json_str "$SIP_SERVER"),\"SIP_USER\":$(json_str "$SIP_USER"),\"SIP_DIAL\":$(json_str "$SIP_DIAL"),
\"CODEC\":$(json_str "$CODEC"),\"SPK_GAIN\":$(json_str "$SPK_GAIN"),\"SPK_VOL\":$(json_str "$SPK_VOL"),
\"MIC_VOL\":$(json_str "$MIC_VOL"),\"MIC_GAIN\":$(json_str "$MIC_GAIN"),\"AEC_MODE\":$(json_str "$AEC_MODE"),
\"NS_LEVEL\":$(json_str "$NS_LEVEL"),\"HAS_PASS\":$(json_str "$([ -n "$SIP_PASS" ] && echo 1)")}}"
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
	sip)
		load_conf
		SIP_SERVER="$(form_get SIP_SERVER)"
		SIP_USER="$(form_get SIP_USER)"
		SIP_DIAL="$(form_get SIP_DIAL)"
		CODEC="$(form_get CODEC)"
		p="$(form_get SIP_PASS)"
		[ -n "$p" ] && SIP_PASS="$p"
		printf '%s' "$SIP_SERVER" | grep -qE '^[A-Za-z0-9.-]{1,64}$' || fail "Invalid server address"
		printf '%s' "$SIP_USER$SIP_DIAL" | grep -qE '^[A-Za-z0-9_.+*#-]{2,64}$' || fail "Invalid extension or dial number"
		case "$CODEC" in g722 | pcmu) ;; *) fail "Invalid codec" ;; esac
		save_conf
		restart_service
		reply '{"ok":true}'
		;;
	mixer)
		load_conf
		SPK_GAIN="$(form_get SPK_GAIN)"
		SPK_VOL="$(form_get SPK_VOL)"
		MIC_VOL="$(form_get MIC_VOL)"
		MIC_GAIN="$(form_get MIC_GAIN)"
		AEC_MODE="$(form_get AEC_MODE)"
		NS_LEVEL="$(form_get NS_LEVEL)"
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
		[ -n "$ssid" ] || fail "SSID is required"
		[ "${#pass}" -ge 8 ] || fail "Wi-Fi password must be at least 8 characters"
		wlan configure "$ssid" "$pass" >/dev/null 2>&1 || fail "Could not save Wi-Fi settings"
		(sleep 2 && reboot) >/dev/null 2>&1 &
		reply '{"ok":true,"reboot":true}'
		;;
	password)
		check_auth
		new="$(form_get new)"
		[ "${#new}" -ge 6 ] || fail "New password must be at least 6 characters"
		printf 'root:%s\n' "$new" | chpasswd -c sha512 >/dev/null 2>&1 || fail "Could not change password"
		reply '{"ok":true}'
		;;
	reboot)
		(sleep 1 && reboot) >/dev/null 2>&1 &
		reply '{"ok":true,"reboot":true}'
		;;
	*)
		fail "Unknown action"
		;;
esac
