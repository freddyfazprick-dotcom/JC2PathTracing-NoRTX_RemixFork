#!/bin/sh
# Tests of HNFX that need neither Unreal nor Windows. d3d_test.exe is only built here; run it on Windows, or with Wine and DXVK.
set -e
cd "$(dirname "$0")"; O=${1:-/tmp/hnfx-tests}; mkdir -p "$O"; P=../HNFX/Source/HNFX/Private
cmp $P/softrt.h ../../jc2fx/softrt.h; cmp $P/camlink.h ../../jc2fx/camlink.h
python3 -m ziglang c++ -std=c++11 -O2 -Wall -Wextra -Werror -Wno-unused-function -Wno-c99-extensions -fsanitize=undefined -fno-sanitize-recover=undefined -o "$O/world_test" world_test.cpp &
W=$!; python3 -m ziglang c++ -target x86_64-windows-gnu -std=c++11 -O2 -Wall -Wextra -Werror -Wno-unused-function -Wno-keyword-macro -o "$O/d3d_test.exe" d3d_test.cpp -ld3d11
wait $W; "$O/world_test"
