# Third-party notices

pipecat.cpp is a port of [Pipecat](https://github.com/pipecat-ai/pipecat) (BSD 2-Clause, Copyright (c) Daily; see
`LICENSE`). The libraries below are not kept in this repository: they come from your system or vcpkg, or are
fetched when CMake configures the build. Each keeps its own license. If you distribute binaries, include the
license texts of the parts you linked.

| Component | Used for | License |
|---|---|---|
| [Boost](https://www.boost.org) | Asio, Beast, JSON, URL, Test | Boost Software License 1.0 |
| [OpenSSL](https://www.openssl.org) 3 | TLS | Apache-2.0 |
| [zlib](https://zlib.net) | OpenSSL dependency in Windows builds | zlib |
| [ONNX Runtime](https://github.com/microsoft/onnxruntime) | ONNX models | MIT |
| [miniaudio](https://github.com/mackron/miniaudio) | Local audio | Public domain or MIT-0 |
| [OpenCV](https://opencv.org) 4 (optional) | Images, video capture | Apache-2.0 |
| [llama.cpp](https://github.com/ggml-org/llama.cpp), ggml (optional) | In-process LLM | MIT |
| [whisper.cpp](https://github.com/ggml-org/whisper.cpp) (optional) | In-process speech to text | MIT |
| [libdatachannel](https://github.com/paullouisageneau/libdatachannel) (optional) | WebRTC | MPL-2.0 |
| [libjuice](https://github.com/paullouisageneau/libjuice) (with libdatachannel) | ICE | MPL-2.0 |
| [libsrtp](https://github.com/cisco/libsrtp) (with libdatachannel) | SRTP | BSD 3-Clause |
| [usrsctp](https://github.com/sctplab/usrsctp) (with libdatachannel) | Data channels | BSD 3-Clause |
| [plog](https://github.com/SergiusTheBest/plog) (with libdatachannel) | Logging | MIT |
| [nlohmann/json](https://github.com/nlohmann/json) (with libdatachannel) | JSON | MIT |
| [Opus](https://github.com/xiph/opus) (optional) | WebRTC audio | BSD 3-Clause |
| [Piper](https://github.com/OHF-Voice/piper1-gpl) (optional, separate process, `scripts/pi`) | Text to speech on a Raspberry Pi | GPL-3.0; each voice has its own license |

MPL-2.0 (libdatachannel, libjuice): a binary that links them must say where their source is. It is at the links
above, at the version set in `cmake/PipecatDependencies.cmake`; this project does not modify it.

[OpenVINO Model Server](https://github.com/openvinotoolkit/model_server) (Apache-2.0) runs as a separate container
in some examples and is not linked. `examples/haru_voice_bot/server` runs [Haru-4B](https://huggingface.co/higurashi-ai/Haru-4B)
through `haru-speech-mlx` (both Apache-2.0), which `uv` installs when you run it; neither is part of this repository. Model licenses are listed in `README.md` and `data/README.md`.

## Web client (`web/`)

Unlike the libraries above, the web client contains source copied into this repository:

- `web/src/components/pipecat/`, `web/src/hooks/use-pipecat-*` and `web/src/lib/` come from
  [Pipecat UI](https://github.com/pipecat-ai/pipecat-ui) (BSD 2-Clause, Copyright (c) Daily, the same license as
  `LICENSE`).
- `web/src/components/ui/` is generated from [shadcn/ui](https://github.com/shadcn-ui/ui) and is used under this
  license:

```
MIT License

Copyright (c) 2023 shadcn

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

The npm packages the client depends on (React, Vite, Tailwind CSS, `@pipecat-ai/*` and others) are installed by
`npm install` and are not kept in this repository; each keeps its own license.
