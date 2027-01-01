#!/usr/bin/env bash
# Builds WebRTC's audio processing (echo cancelling in calls) as a static library, once, into build-deps/.
# The car has a copy of its own, but tied to a version of Abseil that differs between firmwares.
# Needs meson and ninja (apt install meson ninja-build). About 5 minutes on 2 cores.
set -euo pipefail
cd "$(dirname "$0")/.."

NAME=webrtc-audio-processing-2.1
SHA256=ae9302824b2038d394f10213cab05312c564a038434269f11dbf68f511f9f9fe
OUT="$PWD/build-deps/webrtc-apm"
[ -f "$OUT/lib/pkgconfig/webrtc-audio-processing-2.pc" ] && { echo "$OUT is there already"; exit 0; }

WORK="$PWD/build-deps/work"
mkdir -p "$WORK"
cd "$WORK"
[ -f "$NAME.tar.xz" ] || curl -fL --retry 3 -o "$NAME.tar.xz" \
    "https://freedesktop.org/software/pulseaudio/webrtc-audio-processing/$NAME.tar.xz"
echo "$SHA256  $NAME.tar.xz" | sha256sum -c --quiet
rm -rf "$NAME"
tar -xf "$NAME.tar.xz"
# Abseil comes along as a subproject; meson checks its hash as well.
[ -f out/build.ninja ] || meson setup out "$NAME" --prefix="$OUT" --libdir=lib --buildtype=release -Db_ndebug=true \
    --default-library=static \
    --force-fallback-for=absl_base,absl_flags,absl_strings,absl_numeric,absl_synchronization,absl_bad_optional_access
ninja -j "${CMAKE_BUILD_PARALLEL_LEVEL:-6}" -C out webrtc/modules/audio_processing/libwebrtc-audio-processing-2.a
meson install -C out --no-rebuild --quiet 2>/dev/null || ninja -C out install
mkdir -p "$OUT/licenses"
cp "$NAME/COPYING" "$OUT/licenses/webrtc-audio-processing-COPYING"
cp "$NAME"/subprojects/abseil-cpp-*/LICENSE "$OUT/licenses/abseil-LICENSE"
cd ../..
rm -rf "$WORK"
echo "$OUT"
