#!/bin/bash
# Installs the Quillmount auto-mount helper (run as root; the app does this through
# the standard password dialog). No restart, no kernel or system extension:
# it is an ordinary launchd daemon and is removed by uninstall-daemon.sh.
#   usage: install-daemon.sh /path/to/quillmount
set -euo pipefail
[ "$(id -u)" -eq 0 ] || { echo "run with sudo" >&2; exit 1; }
SRC="${1:?path to the quillmount binary}"
DST=/Library/PrivilegedHelperTools/com.williamsepahi.Quillmount.helper
PLIST=/Library/LaunchDaemons/com.williamsepahi.Quillmount.daemon.plist
LABEL=com.williamsepahi.Quillmount.daemon

launchctl bootout system/$LABEL 2>/dev/null || true
mkdir -p /Library/PrivilegedHelperTools
# A root-owned copy: the daemon must never run a binary a user could replace.
install -o root -g wheel -m 0755 "$SRC" "$DST"
cat > "$PLIST" <<PL
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key><string>$LABEL</string>
	<key>ProgramArguments</key><array><string>$DST</string><string>daemon</string></array>
	<key>RunAtLoad</key><true/>
	<key>KeepAlive</key><true/>
	<key>ExitTimeOut</key><integer>30</integer>
	<key>StandardErrorPath</key><string>/var/log/quillmount.log</string>
</dict>
</plist>
PL
chown root:wheel "$PLIST"; chmod 0644 "$PLIST"
launchctl bootstrap system "$PLIST"
echo "Quillmount helper installed and running."
