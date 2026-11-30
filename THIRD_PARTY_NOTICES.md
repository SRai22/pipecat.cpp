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

MPL-2.0 (libdatachannel, libjuice): a binary that links them must say where their source is. It is at the links
above, at the version set in `cmake/PipecatDependencies.cmake`; this project does not modify it.

[OpenVINO Model Server](https://github.com/openvinotoolkit/model_server) (Apache-2.0) runs as a separate container
in some examples and is not linked. Model licenses are listed in `README.md` and `data/README.md`.
