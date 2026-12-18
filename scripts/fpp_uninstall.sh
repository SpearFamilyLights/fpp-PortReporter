#!/bin/bash
# fpp-PortReporter uninstall script.
#
# FPP unloads the plugin from fppd before it runs this, and deletes the
# plugin's folder after it. Outside that folder the plugin leaves two things:
#
#   its settings file            config/plugin.fpp-PortReporter
#   two messages kept by the     <prefix>/<board id>/config
#   MQTT broker (retained)       <prefix>/<board id>/files
#
# A real uninstall removes both. A Reinstall (FPP_PLUGIN_REINSTALL=1, FPP 10.4
# and later) keeps both: the plugin is back a moment later with the same board
# id, and to whatever listens on the broker an empty config message means
# "forget this box".
#
# Nothing in here can make the uninstall fail.

if [ "${FPP_PLUGIN_REINSTALL:-0}" = "1" ]; then
    echo "fpp-PortReporter: reinstall, keeping the settings and the broker's retained messages"
    exit 0
fi

FPPDIR="${FPPDIR:-/opt/fpp}"
if [ -r "${FPPDIR}/scripts/common" ]; then
    . "${FPPDIR}/scripts/common" # sets MEDIADIR
fi
MEDIADIR="${MEDIADIR:-/home/fpp/media}"
CFG="${MEDIADIR}/config/plugin.fpp-PortReporter"

# The value of one setting as FPP saved it (Key = "value"), empty if not there.
saved() {
    [ -r "$CFG" ] || return 0
    sed -n "s/^[[:space:]]*$1[[:space:]]*=[[:space:]]*\"\(.*\)\"[[:space:]]*\$/\1/p" "$CFG" | tail -n 1
}

BOARD="$(saved BoardId)"
PREFIX="$(saved TopicPrefix)"
PREFIX="${PREFIX:-portreporter}"

# The plugin's own rule for both: words of lower case letters and digits joined
# by single hyphens, the prefix one or more of those joined by '/'. Anything
# else was never published under, and never goes into a topic here.
WORD='[a-z0-9]+(-[a-z0-9]+)*'
if [[ "$BOARD" =~ ^${WORD}$ && ${#BOARD} -le 48 && "$PREFIX" =~ ^${WORD}(/${WORD})*$ && ${#PREFIX} -le 64 ]]; then
    # An empty retained message removes the one the broker keeps. Sent with
    # FPP's own "MQTT" command, so it goes out on the connection FPP has to
    # the broker. That command exists only while FPP has MQTT set up; without
    # it, or with the broker away, the messages stay until something else
    # clears them.
    for LEAF in config files; do
        if curl -s -f -m 5 -o /dev/null -X POST -H 'Content-Type: application/json' \
            --data "{\"command\":\"MQTT\",\"args\":[\"${PREFIX}/${BOARD}/${LEAF}\",\"\",\"true\"]}" \
            http://localhost/api/command; then
            echo "fpp-PortReporter: asked FPP to clear ${PREFIX}/${BOARD}/${LEAF} on the broker"
        else
            echo "fpp-PortReporter: could not clear ${PREFIX}/${BOARD}/${LEAF} on the broker (FPP's MQTT not set up, or fppd not running)"
        fi
    done
else
    echo "fpp-PortReporter: no board id was set, nothing to clear on the broker"
fi

rm -f "$CFG"
echo "fpp-PortReporter: settings removed"
exit 0
