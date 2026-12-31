#!/bin/bash
set -eu
umask 077
dir="$HOME/Library/Logs/MiDisplay/GameMouse"
control="$dir/active.txt"
now=$(date +%s)
expires=0
if [[ -f "$control" ]]; then
  raw=$(cat "$control")
  if [[ "$raw" =~ ^[1-9][0-9]{0,11}$ ]]; then expires="$raw"; fi
fi
case "${1:-status}" in
  stop)
    rm -f -- "$control"
    expires=0
    echo "Stop requested. Wait for the recorder to flush before copying."
    ;;
  start)
    duration=${2:-1800}
    [[ "$duration" =~ ^[1-9][0-9]{0,3}$ && "$duration" -le 3600 ]] || { echo 'Expected 1-3600 seconds' >&2; exit 1; }
    [[ $expires -le $now ]] || { echo 'An active request already exists. Stop it first.' >&2; exit 1; }
    mkdir -p "$dir"
    expires=$((now+duration))
    while [[ -e "$dir/mac-$expires.mgt" ]]; do expires=$((expires-1)); done
    [[ $expires -gt $now ]] || { echo 'Choose a longer duration.' >&2; exit 1; }
    tmp=$(mktemp "$dir/.request.XXXXXX")
    trap 'rm -f -- "$tmp"' EXIT
    printf %s "$expires" >"$tmp"
    mv -f -- "$tmp" "$control"
    echo 'Recording requested. Check status after 2 seconds to verify the app is writing.'
    ;;
  status) ;;
  *) echo "Usage: bash $0 start [seconds] | status | stop" >&2; exit 1 ;;
esac
if [[ $expires -gt $now ]]; then
  file="$dir/mac-$expires.mgt"
  echo "Request expires in $((expires-now)) s. Target: $file"
  if [[ -f "$file" ]]; then echo "Current bytes: $(wc -c < "$file")"; fi
else echo "No active request. Files: $dir"; fi
