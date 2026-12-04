#!/usr/bin/env bash
# Live device logs from the syslog sink (syslog_sink.c): the firmware sends
# every ESP_LOG line over UDP to the provisioned telemetry.syslogIp:syslogPort
# (this machine, port 5514 on the bench unit). Prints them with local time.
#
#   tools/logs.sh                 # follow
#   tools/logs.sh -s device.log   # follow and also append to a file
#   tools/logs.sh -p 514          # another port
#
# Only one program can listen on the port at a time. Over USB, the serial
# console works too: tools/idf.sh -p /dev/cu.usbmodem1101 monitor
set -euo pipefail

port="${SYSLOG_PORT:-5514}"
save=""
while getopts "p:s:h" opt; do
    case "$opt" in
        p) port="$OPTARG" ;;
        s) save="$OPTARG" ;;
        *) sed -n '2,11p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2 ;;
    esac
done

exec python3 -u - "$port" "$save" <<'EOF'
import datetime, re, socket, sys

port, save = int(sys.argv[1]), sys.argv[2]
out = open(save, "a", buffering=1) if save else None
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind(("0.0.0.0", port))
print(f"[logs] listening on UDP {port}; Ctrl-C to stop", file=sys.stderr)
prefix = re.compile(r"^<\d+>chasqui-device: ")
try:
    while True:
        data, (host, _) = sock.recvfrom(2048)
        line = prefix.sub("", data.decode("utf-8", "replace")).rstrip()
        stamped = f"{datetime.datetime.now():%H:%M:%S.%f}"[:-3] + f" {host} {line}"
        print(stamped)
        if out:
            out.write(stamped + "\n")
except KeyboardInterrupt:
    pass
EOF
