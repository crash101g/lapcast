#!/bin/bash
# Pause AirShow's Wi-Fi Direct listening while a laptop is streaming.
# Listening takes the Wi-Fi card off the home channel for 500 ms of every second,
# which makes the picture stutter. AirShow turns it back on every 60 s, so this
# re-checks every 3 s. Needs the netdev group. Exits when AirShow does.
# Usage: listen-watch.sh <airshow-pid> <airshow-log> <wifi-interface>
set -u
pid=$1 log=$2 ifname=$3
W=fi.w1.wpa_supplicant1
listen() {
  local obj
  obj=$(busctl --system call $W /fi/w1/wpa_supplicant1 $W GetInterface s "$ifname" | cut -d'"' -f2)
  [ -n "$obj" ] || return 1
  busctl --system call $W "$obj" $W.Interface.P2PDevice ExtendedListen 'a{sv}' 2 \
    period i "$1" interval i "$2"
}
state=on
# Stopped early while AirShow still runs: make the PC discoverable again.
trap 'kill -0 "$pid" 2>/dev/null && [ $state = off ] && listen 500 1000; exit 0' TERM INT
while kill -0 "$pid" 2>/dev/null; do
  last=$(grep -aE '^Miracast: (streaming from|session ended)' "$log" | tail -1)
  case $last in
    *streaming*)
      listen 0 0 || echo "could not pause listening"
      [ $state = on ] && echo "$(date +%T) streaming: listening paused"
      state=off ;;
    *)
      if [ $state = off ]; then
        listen 500 1000 && echo "$(date +%T) idle: listening resumed" && state=on
      fi ;;
  esac
  sleep 3 & wait $!
done
