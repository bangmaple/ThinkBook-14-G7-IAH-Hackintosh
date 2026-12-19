#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
SDK="${MAC_KERNEL_SDK:-}"
LILU_INC="${LILU_DIR:-}"

if [ -z "$SDK" ]; then
  if [ -d "$HERE/MacKernelSDK/Headers" ]; then
    SDK="$HERE/MacKernelSDK"
  elif [ -d "/tmp/MacKernelSDK/Headers" ]; then
    SDK="/tmp/MacKernelSDK"
  elif [ "${1:-}" = "--fetch-sdk" ]; then
    SDK="/tmp/MacKernelSDK"
    git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git "$SDK"
    git -C "$SDK" fetch --depth 1 origin a2ba595 || true
    git -C "$SDK" checkout a2ba595 || true
  fi
fi

if [ -z "$LILU_INC" ]; then
  if [ -d "$HERE/Lilu/Headers" ]; then
    LILU_INC="$HERE/Lilu"
  elif [ -d "/tmp/Lilu/Lilu/Headers" ]; then
    LILU_INC="/tmp/Lilu/Lilu"
  elif [ "${1:-}" = "--fetch-sdk" ]; then
    git clone --depth 1 --branch 1.7.2 https://github.com/acidanthera/Lilu.git /tmp/Lilu
    LILU_INC="/tmp/Lilu/Lilu"
  fi
fi

if [ -z "$SDK" ] || [ ! -d "$SDK/Headers" ]; then
  echo "缺少 MacKernelSDK：请设置 MAC_KERNEL_SDK=/path/to/MacKernelSDK 或传入 --fetch-sdk" >&2
  exit 1
fi
if [ -z "$LILU_INC" ] || [ ! -d "$LILU_INC/Headers" ] || [ ! -f "$LILU_INC/Library/plugin_start.cpp" ]; then
  echo "缺少 Lilu 1.7.2 源码头文件：请设置 LILU_DIR=/path/to/Lilu/Lilu 或传入 --fetch-sdk" >&2
  exit 1
fi

RES="$(clang -print-resource-dir)"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/hwpfix-build.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

FLAGS=(
  -arch x86_64
  -mmacosx-version-min=10.15
  -mkernel
  -fapple-kext
  -Os
  -fno-common
  -fno-builtin
  -fno-stack-protector
  -nostdinc
  -DKERNEL
  -DKERNEL_PRIVATE
  -DDRIVER_PRIVATE
  -D__APPLE_API_PRIVATE
  -DPRODUCT_NAME=ThinkBookHWPFix
  -DMODULE_VERSION=1.2.0
  -isystem "$LILU_INC"
  -I"$SDK/Headers"
  -isystem "$RES/include"
)

CXXFLAGS=(
  -std=c++14
  -Wall -Wextra -Werror -Wno-macro-redefined -Wno-unused-parameter
  -Wframe-larger-than=1024
  -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit
  -Wno-deprecated-declarations -Wno-inconsistent-missing-override
)

clang++ "${FLAGS[@]}" "${CXXFLAGS[@]}" \
  -c "$HERE/ThinkBookHWPFix.cpp" -o "$WORK/ThinkBookHWPFix.o"

clang++ "${FLAGS[@]}" "${CXXFLAGS[@]}" \
  -c "$LILU_INC/Library/plugin_start.cpp" -o "$WORK/plugin_start.o"

cat > "$WORK/kmod.c" << 'EOF'
#include <mach/mach_types.h>
extern kern_return_t ThinkBookHWPFix_kern_start(kmod_info_t *ki, void *d);
extern kern_return_t ThinkBookHWPFix_kern_stop(kmod_info_t *ki, void *d);
__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(com.thinkbook.HWPFix, "1.2.0", ThinkBookHWPFix_kern_start, ThinkBookHWPFix_kern_stop)
__private_extern__ kmod_start_func_t *_realmain = ThinkBookHWPFix_kern_start;
__private_extern__ kmod_stop_func_t  *_antimain = ThinkBookHWPFix_kern_stop;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
EOF

clang "${FLAGS[@]}" -c "$WORK/kmod.c" -o "$WORK/kmod.o"

OUT_DIR="${OUT_DIR:-$HERE/build}"
KEXT="$OUT_DIR/ThinkBookHWPFix.kext"
rm -rf "$KEXT"
mkdir -p "$KEXT/Contents/MacOS"
cp "$HERE/Info.plist" "$KEXT/Contents/Info.plist"
plutil -lint "$KEXT/Contents/Info.plist"

clang++ -arch x86_64 -mmacosx-version-min=10.15 -nostdlib -Wl,-kext,-export_dynamic \
  -Wl,-undefined,dynamic_lookup \
  -o "$KEXT/Contents/MacOS/ThinkBookHWPFix" \
  "$WORK/ThinkBookHWPFix.o" "$WORK/plugin_start.o" "$WORK/kmod.o" \
  -L"$SDK/Library/x86_64" -lkmodc++ -lkmod "$RES/lib/darwin/libclang_rt.cc_kext.a"

codesign --force --sign - "$KEXT"
dwarfdump --uuid "$KEXT/Contents/MacOS/ThinkBookHWPFix"
shasum -a 256 "$KEXT/Contents/MacOS/ThinkBookHWPFix"
echo "Built: $KEXT"
