FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    clang \
    llvm \
    liburing-dev \
    libibverbs-dev \
    librdmacm-dev \
    libbpf-dev \
    libelf-dev \
    zlib1g-dev \
    libjemalloc-dev \
    librocksdb-dev \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY makefile main.c kvstore.yaml ./
COPY src ./src

RUN mkdir -p build log \
    && make -j"$(nproc)" \
    && mkdir -p /app/build /app/log \
    && cp kvstore kvstore.yaml /app/ \
    && cp -r build/ebpf /app/build/

WORKDIR /app
EXPOSE 6379

CMD ["./kvstore"]
