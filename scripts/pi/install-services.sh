#!/usr/bin/env bash
# Installs Piper (text to speech) and two systemd user services that start at boot: pipecat-piper (127.0.0.1:8881) and
# pipecat-web (the web UI in ./web, 127.0.0.1:8091). Run it once on the Pi, from the directory that holds run_pi.sh.
# Env: PIPECAT_PI_DATA (default ~/.local/share/pipecat-pi: Python venv and voice), PIPER_VOICE (default en_US-lessac-medium;
# any voice from https://huggingface.co/rhasspy/piper-voices, check its model card for its license).
# Paths must not contain spaces.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
DATA="${PIPECAT_PI_DATA:-$HOME/.local/share/pipecat-pi}"
VOICE="${PIPER_VOICE:-en_US-lessac-medium}"

[ -f "$HERE/piper_server.py" ] || { echo "run this from the pipecat Pi directory (piper_server.py not found)" >&2; exit 1; }
mkdir -p "$DATA/voices"
[ -x "$DATA/venv/bin/python" ] || python3 -m venv "$DATA/venv"
"$DATA/venv/bin/pip" install -q piper-tts

# en_US-lessac-medium -> en/en_US/lessac/medium/en_US-lessac-medium.onnx
IFS=- read -r LOCALE NAME QUALITY <<<"$VOICE"
URL="https://huggingface.co/rhasspy/piper-voices/resolve/main/${LOCALE%%_*}/$LOCALE/$NAME/$QUALITY/$VOICE"
for ext in onnx onnx.json; do
  [ -s "$DATA/voices/$VOICE.$ext" ] || curl -fL -o "$DATA/voices/$VOICE.$ext" "$URL.$ext"
done

UNITS="$HOME/.config/systemd/user"
mkdir -p "$UNITS"
cat >"$UNITS/pipecat-piper.service" <<UNIT
[Unit]
Description=Piper text to speech for pipecat.cpp (127.0.0.1:8881)
[Service]
ExecStart=$DATA/venv/bin/python $HERE/piper_server.py $DATA/voices/$VOICE.onnx 8881
Restart=on-failure
[Install]
WantedBy=default.target
UNIT
cat >"$UNITS/pipecat-web.service" <<UNIT
[Unit]
Description=pipecat.cpp web UI (127.0.0.1:8091)
[Service]
ExecStart=/usr/bin/python3 -m http.server 8091 --bind 127.0.0.1 --directory $HERE/web
Restart=on-failure
[Install]
WantedBy=default.target
UNIT
systemctl --user daemon-reload
systemctl --user enable --now pipecat-piper pipecat-web

# Without linger, user services start only when this user logs in.
loginctl enable-linger "$USER" 2>/dev/null || echo "To start at boot without a login, run: sudo loginctl enable-linger $USER"
echo "Installed. Next: ./run_pi.sh up"
