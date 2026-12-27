#!/bin/bash
# Builds sshd/tests/out/fake_headset.exe (the headset stand-in for LARECOMP_SSHD_STREAM=host; decodes with the system's ffmpeg.exe).
set -e
cd "$(dirname "$0")/../.."
source sshd/tools/env.sh
mkdir -p sshd/tests/out
S=sshd/stream
clang -O2 -g -std=c11 -Wall -Wno-unused-parameter -Wno-format-truncation -D_FILE_OFFSET_BITS=64 -o sshd/tests/out/fake_headset.exe sshd/tests/fake_headset.c -DXRCTL_PURE runtime/xr/xr_controls.c \
    $S/compute_client.c $S/compute_host.c $S/stream_proto.c $S/stream_rx.c $S/save_sync.c $S/sha256.c $S/sshd_save.c $S/save_journal.c $S/devname.c \
    -Iwork/deps-opus/win/include -Lwork/deps-opus/win/lib -lopus -lws2_32 -liphlpapi -lbthprops -lpthread -lm
echo built sshd/tests/out/fake_headset.exe
