#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
clang -O2 -Wall -Wextra -Werror \
    -framework IOKit -framework CoreFoundation \
    phxdp_dmub.c phxdp_aux.c phxdp_direct_aux.c phxdp_lt.c phxdp_stream.c phxdp_ext.c phxdp_main.c \
    -o phxdp
./phxdp selftest
