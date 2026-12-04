FROM debian:bookworm-slim AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    cmake \
    libpq-dev \
    libssl-dev \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . /src/core

RUN cmake -S /src/core -B /src/core/build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build /src/core/build -j

FROM debian:bookworm-slim AS runtime

RUN apt-get update && apt-get install -y --no-install-recommends \
    libpq5 \
    libssl3 \
    ca-certificates \
    wget \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY --from=builder /src/core/build/paystream_core /app/paystream_core

EXPOSE 8080 8081
ENTRYPOINT ["/app/paystream_core"]
CMD ["--mode", "api", "--port", "8080"]
