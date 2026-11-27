#!/bin/sh
# Runs inside the model server image (see docker-compose.yml).
set -e
ovms=/ovms/bin/ovms

setup() {  # model task device [task options...]
  model=$1 task=$2 device=$3
  shift 3
  if [ ! -f "/models/$model/graph.pbtxt" ]; then
    $ovms --pull --source_model "$model" --model_repository_path /models --task "$task" --target_device "$device" "$@"
  fi
  # Rewritten every time, so switching between CPU and GPU needs no new download.
  $ovms --configure --model_path "/models/$model" --task "$task" --target_device "$device" "$@"
  $ovms --add_to_config --config_path /models/config.json --model_name "$model" --model_path "$model"
}

rm -f /models/config.json  # serve only the models chosen now
# "none": that model is served elsewhere (LLM_BASE_URL, or ../llamacpp_voice_bot).
[ "$LLM_MODEL" = none ] || setup "$LLM_MODEL" text_generation "$LLM_DEVICE" --cache_size 2
[ "$STT_MODEL" = none ] || setup "$STT_MODEL" speech2text "$STT_DEVICE"
setup "$TTS_MODEL" text2speech "$TTS_DEVICE" --model_type kokoro
