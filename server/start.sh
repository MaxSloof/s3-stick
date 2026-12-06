#!/bin/bash
# Starts audio.cpp, llama-server and the relay. Ctrl+C stops everything this script started.
cd "$(dirname "$0")" || exit 1
LOGS=$(mktemp -d)
trap 'kill $(jobs -p) 2>/dev/null' EXIT

# start <name> <port> <command...>: runs the command in the background, unless the port already has a healthy server.
start() {
  local name=$1 port=$2
  shift 2
  if curl -sf -m 2 "http://127.0.0.1:$port/health" >/dev/null; then
    echo "$name is already running on :$port"
    return
  fi
  echo "Starting $name on :$port (log: $LOGS/$name.log)"
  "$@" --host 127.0.0.1 --port "$port" >"$LOGS/$name.log" 2>&1 &
  local pid=$!
  until curl -sf -m 2 "http://127.0.0.1:$port/health" >/dev/null; do
    if ! kill -0 $pid 2>/dev/null; then
      echo "$name failed to start:"
      tail -n 15 "$LOGS/$name.log"
      return 1
    fi
    sleep 0.5
  done
}

start audiocpp 8080 audiocpp_server --backend metal --task asr --family parakeet_tdt --model-id parakeet \
  --model ~/models/Parakeet-TDT-0.6B-v3-GGUF/parakeet-tdt-0.6b-v3-q8_0.gguf || exit 1
start llama 8081 llama-server -np 1 -c 8192 -m ~/models/gemma-3-4b-it-GGUF/gemma-3-4b-it-Q4_K_M.gguf ||
  echo "Continuing without cleanup: you get the raw transcript"
python3 relay.py
