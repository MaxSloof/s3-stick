#!/bin/bash
# Starts audio.cpp, llama-server, the relay and the notes dashboard. Ctrl+C stops everything this script started.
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

# Another app on this Mac may have its own llama-server on :8080 (Toledo did): /health says "ok" there too, and the
# relay would send the audio to the wrong model and fail with a 501. Only llama-server answers /props, audio.cpp doesn't.
if curl -sf -m 2 "http://127.0.0.1:8080/props" >/dev/null; then
  echo "Port 8080 is a llama-server, not Parakeet. Another app is using it; quit that app and run this again."
  exit 1
fi
start audiocpp 8080 audiocpp_server --backend metal --task asr --family parakeet_tdt --model-id parakeet \
  --model ~/models/Parakeet-TDT-0.6B-v3-GGUF/parakeet-tdt-0.6b-v3-q8_0.gguf || exit 1
start llama 8081 llama-server -np 1 -c 8192 -m ~/models/gemma-3-4b-it-GGUF/gemma-3-4b-it-Q4_K_M.gguf ||
  echo "Continuing without cleanup: you get the raw transcript"
# The dashboard (http://127.0.0.1:8788) runs next to the relay. Speaker separation needs sherpa-onnx; uv provides it
# without installing anything globally, otherwise pip3 install sherpa-onnx numpy.
if command -v uv >/dev/null && ! python3 -c "import sherpa_onnx" 2>/dev/null; then
  uv run --quiet --with sherpa-onnx --with numpy python dashboard.py &
else
  python3 dashboard.py &
fi
python3 relay.py
