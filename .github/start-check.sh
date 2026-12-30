#!/bin/bash
set -e
server="$1"
app="$2"

export HOME="$(mktemp -d)"
export APPIMAGE_EXTRACT_AND_RUN=1

$server > "$HOME/server.log" 2>&1 &
server_pid=$!

answer=000
for _ in $(seq 30); do
  sleep 2
  answer="$(curl -sk -o /dev/null -w '%{http_code}' https://localhost:47990/ || true)"
  [[ "$answer" =~ ^[234] ]] && break
done
tail -40 "$HOME/server.log"
kill "$server_pid" 2>/dev/null || true

if ! [[ "$answer" =~ ^[234] ]]; then
  echo "The server does not answer"
  exit 1
fi

if [ -n "$app" ] && ldd "$(command -v "$app")" | grep 'not found'; then
  echo "The app misses a library"
  exit 1
fi
echo "The server answers with $answer"
