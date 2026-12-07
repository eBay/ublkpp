FROM ubuntu:24.04

RUN set -eux; \
    apt-get update; \
    apt-get upgrade -y; \
    apt-get install -y --no-install-recommends fio; \
    rm -rf /var/lib/apt/lists/*

COPY ublkpp_disk /usr/local/bin/

ENTRYPOINT ["/usr/local/bin/ublkpp_disk"]
