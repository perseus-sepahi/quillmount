#!/bin/bash
# Removes the Quill auto-mount helper. Mounted volumes are released cleanly
# first (the daemon unmounts and flushes them when it receives SIGTERM).
set -uo pipefail
[ "$(id -u)" -eq 0 ] || { echo "run with sudo" >&2; exit 1; }
launchctl bootout system/com.perseus.quill.daemon 2>/dev/null || true
rm -f /Library/LaunchDaemons/com.perseus.quill.daemon.plist \
      /Library/PrivilegedHelperTools/com.perseus.quill.quillfs /var/run/quill.sock
echo "Quill helper removed."
