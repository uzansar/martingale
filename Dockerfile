# ==============================================================================
# Stage 1: Build C++20 martingale_server daemon binary
# ==============================================================================
FROM ubuntu:24.04 AS builder

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    g++ \
    cmake \
    ninja-build \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY include ./include
COPY src ./src

RUN cmake -B build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DMARTINGALE_BUILD_TESTS=OFF \
    -DMARTINGALE_BUILD_BENCHMARKS=OFF \
    -DMARTINGALE_WARNINGS_AS_ERRORS=ON \
    && cmake --build build --target martingale_server

RUN mkdir -p /app/bin && cp build/martingale_server /app/bin/martingale_server

# ==============================================================================
# Stage 2: Lightweight Python 3.12 + FastAPI WebSocket Runtime
# ==============================================================================
FROM python:3.12-slim AS runtime

RUN apt-get update && apt-get install -y --no-install-recommends \
    libstdc++6 \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY server/requirements.txt ./server/requirements.txt
RUN pip install --no-cache-dir -r server/requirements.txt

COPY --from=builder /app/bin /app/bin
COPY server ./server
COPY web ./web

ENV MARTINGALE_SERVER_BIN=/app/bin/martingale_server \
    MARTINGALE_WAL_PATH=/tmp/martingale_wal.jrn \
    PYTHONUNBUFFERED=1

EXPOSE 8501

CMD ["sh", "-c", "uvicorn server.main:app --host 0.0.0.0 --port ${PORT:-8501}"]
