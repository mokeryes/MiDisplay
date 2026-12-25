#!/bin/zsh
# Explicit opt-in. Starting the lab never stops or replaces the installed client.
set -eu
case "${1:---native}" in
  --native)
    app=/Applications/MiDisplay.app
    [[ -x "$app/Contents/MacOS/MiDisplay" ]] || { echo "MiDisplay is not installed" >&2; exit 1; }
    if pgrep -fx "$app/Contents/MacOS/MiDisplay" >/dev/null; then
      echo "Installed MiDisplay already running"
      exit 0
    fi
    exec open -g "$app" ;;
  --gpui) exec open "${0:A:h}/../../build/g4/MiDisplay.app" ;;
  --preview) exec open "${0:A:h}/../../build/MiDisplay-G2.app" ;;
  *) echo "usage: launch.sh [--native | --gpui | --preview]" >&2; exit 2 ;;
esac
