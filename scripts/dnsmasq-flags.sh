#!/bin/sh
#
# Sourced by the build scripts.  Read dnsmasq.config and produce the
# dnsmasq COPTS string (e.g. "-DNO_DHCP6 -DNO_SCRIPT").
#
# Requires PROJ to point at the pocketpxe source tree.
#

: "${PROJ:?PROJ is not set}"

DNSMASQ_CONFIG_FILE=${DNSMASQ_CONFIG_FILE:-"$PROJ/dnsmasq.config"}

# Defaults matching dnsmasq's src/config.h.
DNSMASQ_DHCP=1
DNSMASQ_DHCP6=1
DNSMASQ_TFTP=1
DNSMASQ_SCRIPT=1
DNSMASQ_AUTH=1
DNSMASQ_IPSET=1
DNSMASQ_LOOP=1
DNSMASQ_DUMPFILE=1
DNSMASQ_INOTIFY=1
DNSMASQ_BROKEN_RTC=0
DNSMASQ_EXTRA_COPTS=

if [ -f "$DNSMASQ_CONFIG_FILE" ]; then
    # shellcheck disable=SC1090
    . "$DNSMASQ_CONFIG_FILE"
fi

for _name in DNSMASQ_DHCP DNSMASQ_DHCP6 DNSMASQ_TFTP DNSMASQ_SCRIPT \
             DNSMASQ_AUTH DNSMASQ_IPSET DNSMASQ_LOOP DNSMASQ_DUMPFILE \
             DNSMASQ_INOTIFY DNSMASQ_BROKEN_RTC; do
    eval "_value=\${$_name}"
    case "$_value" in
        0|1) ;;
        *)
            echo "dnsmasq.config: $_name must be 0 or 1 (got '$_value')" >&2
            exit 1
            ;;
    esac
done

_copts=
[ "$DNSMASQ_DHCP" = 1 ] || _copts="$_copts -DNO_DHCP"
[ "$DNSMASQ_DHCP6" = 1 ] || _copts="$_copts -DNO_DHCP6"
[ "$DNSMASQ_TFTP" = 1 ] || _copts="$_copts -DNO_TFTP"
[ "$DNSMASQ_SCRIPT" = 1 ] || _copts="$_copts -DNO_SCRIPT"
[ "$DNSMASQ_AUTH" = 1 ] || _copts="$_copts -DNO_AUTH"
[ "$DNSMASQ_IPSET" = 1 ] || _copts="$_copts -DNO_IPSET"
[ "$DNSMASQ_LOOP" = 1 ] || _copts="$_copts -DNO_LOOP"
[ "$DNSMASQ_DUMPFILE" = 1 ] || _copts="$_copts -DNO_DUMPFILE"
[ "$DNSMASQ_INOTIFY" = 1 ] || _copts="$_copts -DNO_INOTIFY"
[ "$DNSMASQ_BROKEN_RTC" = 1 ] && _copts="$_copts -DHAVE_BROKEN_RTC"

DNSMASQ_COPTS=${_copts# }
if [ -n "$DNSMASQ_EXTRA_COPTS" ]; then
    DNSMASQ_COPTS="$DNSMASQ_COPTS $DNSMASQ_EXTRA_COPTS"
fi
export DNSMASQ_COPTS

unset _name _value _copts
