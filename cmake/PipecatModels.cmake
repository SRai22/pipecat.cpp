# Model files are downloaded from Hugging Face when the build is configured, not kept in the repository.
# Each is pinned to a revision and a SHA256; a file already there with that hash is not fetched again, so an
# offline build can point PIPECAT_MODELS_DIR at a directory filled beforehand.
set(PIPECAT_MODELS_DIR "${CMAKE_CURRENT_BINARY_DIR}/models" CACHE PATH "Where model files are downloaded to")

function(pipecat_download_model name repo revision file sha256)
  message(STATUS "Model ${name} (${repo})")
  file(DOWNLOAD "https://huggingface.co/${repo}/resolve/${revision}/${file}" "${PIPECAT_MODELS_DIR}/${name}"
    EXPECTED_HASH SHA256=${sha256} TLS_VERIFY ON)
  set_property(GLOBAL APPEND PROPERTY PIPECAT_MODEL_FILES "${PIPECAT_MODELS_DIR}/${name}")
endfunction()

# Silero VAD v6.2 (MIT). Its authors publish on GitHub only; this mirror holds the identical file.
pipecat_download_model(silero_vad.onnx
  istupakov/silero-vad-onnx b3e3ee3cce4c11ceb63b1a0b229d916069c1ddf6 silero_vad.onnx
  1a153a22f4509e292a94e67d6f9b85e8deb25b4988682b7e174c65279d8788e3)
pipecat_download_model(smart-turn-v3.2-cpu.onnx
  pipecat-ai/smart-turn-v3 f766f81d3cfdf7737ac64aad813d91bbfd56bf93 smart-turn-v3.2-cpu.onnx
  2bb026316b14a660486a75b1733cd3fbab8c2fd0314dc9af7be49f8cca967e4f)
# Not run by the library yet.
pipecat_download_model(backchannel-fp32.onnx
  pipecat-ai/backchannel-detector 4896f4774cdf1a9c5b581b0cd4a0c4000e8bb854 backchannel-fp32.onnx
  3e5d47740e5f75211cc78c5df701be9afe7b76c4115144212a18598766909240)
pipecat_download_model(backchannel-model.json
  pipecat-ai/backchannel-detector 4896f4774cdf1a9c5b581b0cd4a0c4000e8bb854 model.json
  db970ffd0367225c0482c962e9b70c6553700582c720e35c3dda551ed31b7073)
