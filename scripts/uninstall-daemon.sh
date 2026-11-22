#!/bin/bash
# Removes the Quillmount auto-mount helper. Mounted volumes are released cleanly
# first (the daemon unmounts and flushes them when it receives SIGTERM).
set -uo pipefail
[ "$(id -u)" -eq 0 ] || { echo "run with sudo" >&2; exit 1; }
launchctl bootout system/com.williamsepahi.Quillmount.daemon 2>/dev/null || true
rm -f /Library/LaunchDaemons/com.williamsepahi.Quillmount.daemon.plist \
      /Library/PrivilegedHelperTools/com.williamsepahi.Quillmount.helper /var/run/quillmount.sock
echo "Quillmount helper removed."
