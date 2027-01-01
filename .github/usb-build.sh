#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
mkdir -p usb-build
flags=(-std=gnu++23 -O1 -Wall -Wno-sign-compare -Wno-deprecated-declarations -DUSE_BOOST_REGEX -D_WIN32_WINNT=0x0A00 -I. -Ithird-party -Ithird-party/googletest/googletest/include -Ithird-party/googletest/googletest)
libs=(-lssl -lcrypto -lws2_32 -lmswsock -liphlpapi -lcfgmgr32 -lcrypt32 -lbcrypt -lole32 -lshell32 -ladvapi32 -lwinmm -luuid)

pacman -Q mingw-w64-ucrt-x86_64-{gcc,boost,openssl,nlohmann-json}

build() {
  local name=$1 source=$2
  shift 2
  g++ "${flags[@]}" "$@" -c "$source" -o "usb-build/$name.o"
}

jobs=()
build usb src/platform/windows/usb.cpp & jobs+=($!)
build host src/platform/windows/usb_host.cpp & jobs+=($!)
build test tests/unit/platform/test_usb.cpp & jobs+=($!)
build real tests/usb/real.cpp -DRZ_USB_REAL & jobs+=($!)
build program tests/usb/program.cpp -DRZ_USB_REAL & jobs+=($!)
build gtest third-party/googletest/googletest/src/gtest-all.cc & jobs+=($!)
build main third-party/googletest/googletest/src/gtest_main.cc & jobs+=($!)
good=0
for job in "${jobs[@]}"; do
  wait "$job" || good=1
done
[ "$good" = 0 ]

cd usb-build
g++ -static -o usbtest.exe test.o usb.o host.o gtest.o main.o "${libs[@]}"
g++ -static -o usbreal.exe real.o usb.o host.o "${libs[@]}"
g++ -static -o usbprogram.exe program.o usb.o host.o "${libs[@]}"
ls -l ./*.exe
