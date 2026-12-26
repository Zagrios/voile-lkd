#!/bin/sh
# Obelisk normalizes the store title (including its trademark suffix).
engine=$(dirname "$0")
case "${OBELISK_APP_NAME:-}:${SteamAppId:-}:${SteamGameId:-}" in
  'Rocket League::'|'Rocket League®::')
    echo 'Edge USB: Rocket League, raw HID service' >&2
    if [ -f "$engine/dualsense-mode" ]; then
      echo 'Edge USB: compatibility build, Windows PID 0ce6' >&2
    fi
    exec "$engine/edge-host" "$@" ;;
  *) exec "$engine/obelisk-input.stock" "$@" ;;
esac
