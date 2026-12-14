#!/bin/sh
set -eu

if [ "$(id -u)" -ne 0 ]; then
  echo "Run as root: sudo $0" >&2
  exit 1
fi

PLIST="/Library/LaunchDaemons/dev.fughetta.service.default.plist"
launchctl bootout system/dev.fughetta.service.default >/dev/null 2>&1 || true
rm -f "$PLIST"
rm -f /etc/paths.d/fughetta-service
rm -f /usr/local/bin/fughetta-service
rm -rf /usr/local/libexec/fughetta-service
rm -rf /usr/local/share/fughetta-service
rm -rf /usr/local/share/licenses/fughetta-service
pkgutil --forget dev.fughetta.service >/dev/null 2>&1 || true

echo "Fughetta Service removed. Workspace data and config remain in /var/lib/fughetta-service and /etc/fughetta-service."
