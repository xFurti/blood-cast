#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
binary=$(mktemp)
trap 'rm -f "$binary"' EXIT
cc -std=c11 -O2 -D_GNU_SOURCE -I csrc -I csrc/proto tests/media.c csrc/proto/*-protocol.c \
   -o "$binary" -ldatachannel -lavcodec -lavutil -lswscale -lwayland-client -lgbm \
   -ldrm -lva -lva-drm -lpulse-simple -lpulse -lopus -lpthread -lm
"$binary"
