#!/usr/bin/env bash
# Start the fully local voice bot on a Raspberry Pi 4/5:  ./run_pi.sh up | down | logs | status
# whisper.cpp (speech to text) and llama.cpp (LLM) run in one bot container; Piper (text to speech) and the web UI run
# as systemd user services (see install-services.sh). Layout next to this file:
#   models/ggml-base.en.bin  models/qwen2.5-1.5b-instruct-q4_k_m.gguf   web/ (the built web UI)   piper_server.py
#   images/pipecat-llamacpp-bot.tar.gz   (optional: loaded when the image is not in Docker yet)
# Then open http://localhost:8091 (or tunnel ports 8091 and 7860 over SSH to a laptop). See README.md.
cd "$(dirname "$0")" || exit 1

BOT_IMAGE="${BOT_IMAGE:-pipecat-llamacpp-bot:latest}"
BACKCHANNEL="${BACKCHANNEL:-1}"
LLAMA_MODEL="${LLAMA_MODEL:-/models/qwen2.5-1.5b-instruct-q4_k_m.gguf}"
WHISPER_MODEL="${WHISPER_MODEL:-/models/ggml-base.en.bin}"
PIPER_PORT="${PIPER_PORT:-8881}"

docker info >/dev/null 2>&1 || { echo "cannot talk to Docker (is it installed, and are you in the 'docker' group?)" >&2; exit 1; }

case "${1:-up}" in
  up)
    for f in models/ggml-base.en.bin models/qwen2.5-1.5b-instruct-q4_k_m.gguf web/index.html piper_server.py; do
      [ -f "$f" ] || { echo "missing $f" >&2; exit 1; }
    done
    docker image inspect "$BOT_IMAGE" >/dev/null 2>&1 || {
      [ -f images/pipecat-llamacpp-bot.tar.gz ] || { echo "no $BOT_IMAGE image and no images/pipecat-llamacpp-bot.tar.gz" >&2; exit 1; }
      gunzip -c images/pipecat-llamacpp-bot.tar.gz | docker load || exit 1
    }
    systemctl --user restart pipecat-piper pipecat-web || { echo "services missing: run ./install-services.sh first" >&2; exit 1; }
    echo -n "Waiting for Piper"
    for _ in $(seq 1 30); do curl -sf "http://127.0.0.1:$PIPER_PORT/health" >/dev/null && break; echo -n "."; sleep 1; done
    echo
    curl -sf "http://127.0.0.1:$PIPER_PORT/health" >/dev/null || { echo "Piper is not answering: journalctl --user -u pipecat-piper" >&2; exit 1; }

    # The bot listens on 127.0.0.1:7860, so it shares the host's network.
    docker rm -f pipecat-bot >/dev/null 2>&1
    docker run -d --name pipecat-bot --restart unless-stopped --network host \
      -v "$PWD/models:/models:ro" \
      -e TTS_BASE_URL="http://127.0.0.1:$PIPER_PORT/v1" -e TTS_MODEL=piper -e TTS_VOICE=piper \
      -e LLAMA_MODEL="$LLAMA_MODEL" -e WHISPER_MODEL="$WHISPER_MODEL" \
      -e LLAMA_GPU_LAYERS=0 -e WHISPER_GPU=0 -e BACKCHANNEL="$BACKCHANNEL" \
      "$BOT_IMAGE" >/dev/null || exit 1
    echo "UI: http://localhost:8091   (bot log: ./run_pi.sh logs)"
    ;;
  down)   docker rm -f pipecat-bot; systemctl --user stop pipecat-piper pipecat-web ;;
  logs)   docker logs -f --tail=100 pipecat-bot ;;
  status) docker ps -a --filter name=pipecat-bot --format 'table {{.Names}}\t{{.Status}}'; systemctl --user is-active pipecat-piper pipecat-web ;;
  *) echo "usage: $0 up|down|logs|status" >&2; exit 2 ;;
esac
