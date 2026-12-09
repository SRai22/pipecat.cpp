# The WebSocket voice bot (examples/websocket_voice_bot) on Ubuntu 24.04.
# Build for a Raspberry Pi 4/5 or a Jetson (both linux/arm64) on an arm64 machine or with buildx:
#   docker buildx build --platform linux/arm64 -f docker/Dockerfile -t pipecat-cpp .
# Run:
#   docker run --rm -p 8765:8765 -e DEEPGRAM_API_KEY=... -e OPENAI_API_KEY=... -e CARTESIA_API_KEY=... pipecat-cpp
FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential g++-14 cmake ninja-build ca-certificates libboost-dev libssl-dev && \
    rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN CXX=g++-14 cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DPIPECAT_BUILD_TESTS=OFF && \
    cmake --build build --target example_websocket_voice_bot && \
    cmake --install build --prefix /opt/pipecat && \
    install -D build/examples/example_websocket_voice_bot /opt/pipecat/bin/websocket_voice_bot

FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends libssl3t64 ca-certificates && \
    rm -rf /var/lib/apt/lists/*
COPY --from=build /opt/pipecat /opt/pipecat
ENV LD_LIBRARY_PATH=/opt/pipecat/lib
EXPOSE 8765
ENTRYPOINT ["/opt/pipecat/bin/websocket_voice_bot"]
