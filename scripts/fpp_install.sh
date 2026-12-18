#!/bin/bash
set -e
# fpp-PortReporter install script: build the library on the board. FPP runs it
# on install and again after an update.
cd "$(dirname "$0")/.."
# FPP sets SRCDIR. Run by hand without it, the Makefile's own default applies
# (an empty SRCDIR= on make's command line would override that default).
make ${SRCDIR:+"SRCDIR=${SRCDIR}"}
# No restart is asked for. The plugin declares FPP_PLUGIN_SUPPORTS_UNLOAD: FPP
# unloads the running copy and loads this build as soon as the script is done.
# It publishes nothing until a board id is set on its page.
