#!/bin/sh
# Downloads the radio voice components into data/voice/ (not part of the repository):
#   sherpa-onnx 2.0.3 shared library (Apache-2.0, with onnxruntime, MIT)
#   Supertonic-3 TTS model, int8 (Supertone; OpenRAIL-M model license, MIT code)
#   whisper large-v3, q5_0 (OpenAI, MIT): better Korean than turbo
set -e
cd "$(dirname "$0")/../data" && mkdir -p voice && cd voice
get() { if [ ! -e "$2" ]; then curl -fL --http1.1 -C - -o "$2.part" "$1"; mv "$2.part" "$2"; fi; }
case "$(uname -s)" in
  Linux)  SHERPA=sherpa-onnx-v2.0.3-linux-x64-shared-lib ;;
  *)      SHERPA=sherpa-onnx-v2.0.3-win-x64-shared-MD-Release ;;
esac
get "https://github.com/k2-fsa/sherpa-onnx/releases/download/v2.0.3/$SHERPA.tar.bz2" "$SHERPA.tar.bz2"
[ -d "$SHERPA" ] || tar xjf "$SHERPA.tar.bz2"
TTS=sherpa-onnx-supertonic-3-tts-int8-2026-05-11
get "https://github.com/k2-fsa/sherpa-onnx/releases/download/tts-models/$TTS.tar.bz2" "$TTS.tar.bz2"
[ -d "$TTS" ] || tar xjf "$TTS.tar.bz2"
get "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-large-v3-q5_0.bin" ggml-large-v3-q5_0.bin
echo "data/voice ready"
