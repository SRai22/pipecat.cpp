# Model data

The model files are not kept here. `cmake/PipecatModels.cmake` downloads them from Hugging Face into
`<build dir>/models` (`PIPECAT_MODELS_DIR`), and `cmake --install` puts them next to this file.

- `silero_vad.onnx`: Silero VAD v6.2 (MIT License, https://github.com/snakers4/silero-vad), from the
  mirror https://huggingface.co/istupakov/silero-vad-onnx. Used by `SileroVADAnalyzer`.
- `smart-turn-v3.2-cpu.onnx`: Smart Turn v3.2 end-of-turn model (BSD 2-Clause,
  https://huggingface.co/pipecat-ai/smart-turn-v3). Used by `LocalSmartTurnAnalyzerV3`.
- `backchannel-fp32.onnx`, `backchannel-model.json`: backchannel detector (BSD 2-Clause,
  https://huggingface.co/pipecat-ai/backchannel-detector). Used by `BackchannelDetector`.
