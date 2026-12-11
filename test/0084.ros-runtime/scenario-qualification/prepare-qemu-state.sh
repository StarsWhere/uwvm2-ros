#!/bin/sh
# Only for a fresh disposable qualification VM; never reset existing state.
set -eu
test "$(id -u)" -eq 0
test ! -e /tmp/sros-state
umask 077
mkdir -m 0711 /tmp/sros-state
mkdir -m 0700 /tmp/sros-state/primary /tmp/sros-state/vm
printf 'UWVM-WSEA-STATE-1\n0 0 -\n' > /tmp/sros-state/primary/state
printf 'UWVM-WSEA-STATE-1\n0 0 -\n' > /tmp/sros-state/vm/state
chown 10001:10001 /tmp/sros-state/vm /tmp/sros-state/vm/state
