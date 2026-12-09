# Lifeline "virtual target": the full system on the Linux shim, for
# development, CI and demos without a QNX license. The real target is QNX 8.0
# (see docs/SETUP.md).
#
#   docker build -f docker/Dockerfile -t lifeline-target .
#   docker run --rm -p 7777:7777 --cap-add SYS_NICE --ulimit rtprio=99 lifeline-target

FROM gcc:14 AS build
WORKDIR /src
COPY target/ target/
RUN make -C target -s all

FROM debian:trixie-slim
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends procps \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /opt/lifeline
COPY --from=build /src/target/build/linux-x86_64/bin/ bin/
COPY contracts.toml docker/entrypoint.sh ./
RUN chmod +x entrypoint.sh
ENV LIFELINE_DIR=/var/lifeline
EXPOSE 7777
ENTRYPOINT ["./entrypoint.sh"]
