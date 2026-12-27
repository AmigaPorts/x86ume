# SPDX-License-Identifier: MPL-2.0
FROM amigadev/crosstools:x86_64-linux@sha256:10bd96a7fde51eb7aed42921233d4de3898db08a7103181d812e37249900fef9
RUN apt-get update && apt-get install -y --no-install-recommends device-tree-compiler \
    && rm -rf /var/lib/apt/lists/*
