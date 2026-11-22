#!/usr/bin/env bash
# REAL network impairment with Linux tc netem (delay, jitter, packet loss) on the loopback interface.
# Needs root and the "tc" tool (package iproute2). Not available in every container - then use the server's own
# emulation (--rtt-ms, --loss-pct) instead.
#   sudo tools/netem.sh on  delay 80ms 20ms  loss 1%       # add 80 ms +/-20 ms delay and 1 % packet loss
#   sudo tools/netem.sh off                                 # remove it again
# It affects ALL traffic on "lo" while on, so switch it off after the experiment.
set -euo pipefail
command -v tc >/dev/null || { echo "tc not found (install iproute2), or use the server's --rtt-ms / --loss-pct"; exit 1; }
IF=${NETEM_IF:-lo}
case "${1:-}" in
  on)  shift; tc qdisc replace dev "$IF" root netem "$@"; tc qdisc show dev "$IF" ;;
  off) tc qdisc del dev "$IF" root 2>/dev/null || true; echo "netem removed from $IF" ;;
  *)   echo "usage: $0 on <netem options, e.g. delay 80ms 20ms loss 1%> | off"; exit 2 ;;
esac
