#!/bin/sh
# Builds the webcam components: CamvoyCamera.dll (Windows 11) and CamvoyCamera10*.dll (Windows 10).
set -e
cd "$(dirname "$0")"
F="-std=c++17 -O2 -Wall -Wextra -Wno-cast-function-type -static -static-libgcc -static-libstdc++ -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DNTDDI_VERSION=0x0A000006 -DINITGUID"
L="-lmfplat -lmf -lmfuuid -lole32 -luuid -lksuser -ladvapi32"
M="-fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections"
D="-lstrmiids -lole32 -luuid -ladvapi32 -lshell32 -lwinmm"
S="-s -Wl,--dynamicbase,--nxcompat"
x86_64-w64-mingw32-windres vcam.rc -O coff -o vcam.res
x86_64-w64-mingw32-g++-posix $F -ffunction-sections -fdata-sections -shared -o CamvoyCamera.dll vcam.cpp vcam.res vcam.def $L $S,--gc-sections,--high-entropy-va
x86_64-w64-mingw32-g++-posix $F $M -shared -o CamvoyCamera10.dll dshow.cpp vcam.res dshow.def $D $S,--gc-sections,--high-entropy-va
i686-w64-mingw32-windres vcam.rc -O coff -o vcam32.res
i686-w64-mingw32-g++-posix $F $M -shared -o CamvoyCamera10x86.dll dshow.cpp vcam32.res dshow.def $D $S,--gc-sections,--kill-at,--enable-stdcall-fixup
x86_64-w64-mingw32-g++-posix $F -o vcamtest.exe test.cpp $L -s
x86_64-w64-mingw32-g++-posix $F -o vcamtest10.exe test10.cpp $D -loleaut32 -s
i686-w64-mingw32-g++-posix $F -o vcamtest10x86.exe test10.cpp $D -loleaut32 -s
