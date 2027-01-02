#!/usr/bin/env bash
# Cross compile dav1d (AV1 software decoder) for the console and install it
# into the ps5-payload-sdk sysroot so FFmpeg can link it.
#
# Usage:
#   PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk scripts/ps5/ffmpeg/build_dav1d.sh

set -e

DAV1D_VERSION=1.4.3

if [[ -z "${PS5_PAYLOAD_SDK}" ]]; then
    echo "Please set PS5_PAYLOAD_SDK to the ps5-payload-sdk directory" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
WORK_DIR="${WORK_DIR:-${HOME}/.cache/wiliwili-ps5}"
mkdir -p "${WORK_DIR}"
cd "${WORK_DIR}"

if [[ ! -d "dav1d-${DAV1D_VERSION}" ]]; then
    curl --location --fail --retry 3 --retry-delay 2 --output "dav1d-${DAV1D_VERSION}.tar.gz" \
        "https://github.com/videolan/dav1d/archive/refs/tags/${DAV1D_VERSION}.tar.gz"
    tar -xzf "dav1d-${DAV1D_VERSION}.tar.gz"
fi

cd "dav1d-${DAV1D_VERSION}"
rm -rf build

if [[ -x "${PS5_PAYLOAD_SDK}/bin/prospero-meson" ]]; then
    MESON="${PS5_PAYLOAD_SDK}/bin/prospero-meson setup"
else
    MESON="meson setup --cross-file=${PS5_PAYLOAD_SDK}/toolchain/prospero.ini"
fi
PATH="${PS5_PAYLOAD_SDK}/bin:${PATH}" ${MESON} build \
    --buildtype=release \
    -Denable_tools=false -Denable_tests=false -Dlogging=false
PATH="${PS5_PAYLOAD_SDK}/bin:${PATH}" ninja -C build
PATH="${PS5_PAYLOAD_SDK}/bin:${PATH}" meson install -C build --destdir="${PS5_PAYLOAD_SDK}/target"

echo "dav1d ${DAV1D_VERSION} is installed in ${PS5_PAYLOAD_SDK}/target/user/homebrew" >&2
