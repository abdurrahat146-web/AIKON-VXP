# Builds the Go server plus whisper.cpp (speech-to-text) and ffmpeg.
FROM golang:1.21-alpine AS gobuild
WORKDIR /src
COPY go.mod main.go ./
RUN go build -o /server main.go

FROM debian:bookworm-slim AS whisper
RUN apt-get update && apt-get install -y --no-install-recommends \
    git cmake build-essential ca-certificates curl && rm -rf /var/lib/apt/lists/*
RUN git clone --depth 1 https://github.com/ggml-org/whisper.cpp /w
WORKDIR /w
RUN cmake -B build -DBUILD_SHARED_LIBS=OFF -DWHISPER_BUILD_TESTS=OFF && \
    cmake --build build -j2 --config Release --target whisper-cli
RUN curl -L -o /ggml-tiny.bin https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-tiny.bin

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends ffmpeg libgomp1 && rm -rf /var/lib/apt/lists/*
COPY --from=gobuild /server /server
COPY --from=whisper /w/build/bin/whisper-cli /opt/whisper/whisper-cli
COPY --from=whisper /ggml-tiny.bin /opt/whisper/ggml-tiny.bin
EXPOSE 8080
ENTRYPOINT ["/server"]
