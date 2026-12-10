#!/bin/sh
# Test service for module services. Writes a heartbeat line every second;
# the manager appends it to services/service-test.log.
#
# Crash loop: touch "crash" in the module folder, then Restart the service.
# Each run then exits 1 after a second, and after five runs the manager marks
# it failed.

echo "start pid=$$ uid=$(id -u) dir=$SCHWUNG_MODULE_DIR id=$SCHWUNG_MODULE_ID"
n=0
while true; do
    if [ -f crash ]; then
        sleep 1
        echo "crash file present; exiting 1"
        exit 1
    fi
    n=$((n + 1))
    echo "$(date '+%Y-%m-%d %H:%M:%S') heartbeat $n"
    sleep 1
done
