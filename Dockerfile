FROM ubuntu:24.04@sha256:78d4744ead1f5b19b04d0df558ab182a5300903900755e515b2ca4d10eb2044d AS build
ARG GCC_VERSION=13.3.0-6ubuntu2~24.04.1
ARG MAKE_VERSION=4.3-4.1build2
RUN apt-get update && apt-get install -y --no-install-recommends \
    g++-13=${GCC_VERSION} make=${MAKE_VERSION} libc6-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /app
COPY Makefile ./
COPY src/minivectordb ./src/minivectordb
RUN make -j2 CXX=g++-13

FROM ubuntu:24.04@sha256:78d4744ead1f5b19b04d0df558ab182a5300903900755e515b2ca4d10eb2044d
WORKDIR /app
COPY --from=build /app/build/minivectordb /app/minivectordb
RUN mkdir -p /data
VOLUME ["/data"]
ENTRYPOINT ["/app/minivectordb"]
CMD ["--data-dir", "/data"]
