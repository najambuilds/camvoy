#!/bin/sh
set -e
cd "$(dirname "$0")"
F="-std=c++17 -O2 -Wall -Wextra -Wno-cast-function-type -static -static-libgcc -static-libstdc++ -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DNTDDI_VERSION=0x0A000006 -DINITGUID"
L="-lmfplat -lmf -lmfuuid -lole32 -luuid -lksuser -ladvapi32"
x86_64-w64-mingw32-windres vcam.rc -O coff -o vcam.res
x86_64-w64-mingw32-g++-posix $F -shared -o CamvoyCamera.dll vcam.cpp  vcam.res vcam.def $L -s -Wl,--dynamicbase,--nxcompat,--high-entropy-va
[ -f test.cpp ] && x86_64-w64-mingw32-g++-posix $F -o vcamtest.exe test.cpp $L -s
true
