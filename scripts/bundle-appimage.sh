#!/usr/bin/env bash
# scripts/bundle-appimage.sh
#
# Packages qtpyte-term, the host application, as an AppImage.
#
#   scripts/bundle-appimage.sh
#   scripts/bundle-appimage.sh --ghostty ~/ghostty-vt
#   scripts/bundle-appimage.sh --keep-appdir
#
# Writes dist/qtpyte-term-<version>-x86_64.AppImage. The version is the one in
# pyproject.toml, so the executables and the wheels of a release agree.
#
# Options:
#   --ghostty <prefix>  build on libghostty-vt (scripts/build-ghostty-vt.sh
#                       --prefix <prefix>); default pyte. Also
#                       QTPYTE_GHOSTTY_PREFIX.
#   --build-dir <dir>   default build-linux
#   --keep-appdir       leave AppDir/ behind for inspection
#
# Qt comes from QMAKE, or qmake6/qmake on PATH: the deploy tool has to match
# the Qt the binary linked against. linuxdeploy and its Qt plugin are fetched
# from GitHub on first use; set LINUXDEPLOY_DIR to a directory holding both
# AppImages to use copies you already have.
#
# The AppImage carries Qt but takes glibc from the host, so build it on the
# oldest distribution it should run on. CI uses ubuntu-22.04.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT}"

BUILD_DIR="build-linux"
GHOSTTY="${QTPYTE_GHOSTTY_PREFIX:-}"
KEEP_APPDIR=0
LD_DIR="${LINUXDEPLOY_DIR:-}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir) BUILD_DIR="$2"; shift 2 ;;
        --ghostty) GHOSTTY="$2"; shift 2 ;;
        --keep-appdir) KEEP_APPDIR=1; shift ;;
        -h|--help) sed -n '3,25p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

die() { echo "error: $*" >&2; exit 1; }
say() { echo "==> $*"; }

VERSION="$(sed -n 's/^version = "\([^"]*\)".*/\1/p' pyproject.toml | head -1)"
[[ -n "${VERSION}" ]] || die "could not read the version out of pyproject.toml"

# --- terminal core -----------------------------------------------------------
#
# The backend option is always passed, so an existing build directory switches
# cleanly in either direction instead of keeping whichever core it was first
# configured with.
VT_BACKEND="pyte"
PREFIX_PATH="${CMAKE_PREFIX_PATH:-}"
if [[ -n "${GHOSTTY}" ]]; then
    [[ -f "${GHOSTTY}/lib/cmake/ghostty-vt/ghostty-vt-config.cmake" ]] \
        || die "no libghostty-vt install at ${GHOSTTY} (scripts/build-ghostty-vt.sh --prefix ${GHOSTTY})"
    GHOSTTY="$(cd "${GHOSTTY}" && pwd)"
    VT_BACKEND="ghostty"
    PREFIX_PATH="${GHOSTTY}${PREFIX_PATH:+;${PREFIX_PATH}}"
fi
say "qtpyte-term ${VERSION}, terminal core ${VT_BACKEND}${GHOSTTY:+ (${GHOSTTY})}"

# --- linuxdeploy -------------------------------------------------------------

if [[ -z "${LD_DIR}" ]]; then
    LD_DIR="${ROOT}/.linuxdeploy"
    mkdir -p "${LD_DIR}"
fi

fetch() {
    local name="$1" url="$2"
    if [[ -x "${LD_DIR}/${name}" ]]; then
        say "using ${LD_DIR}/${name}"
        return
    fi
    say "downloading ${name}"
    curl -sSfL -o "${LD_DIR}/${name}" "${url}" \
        || die "could not download ${name}. No network? Set LINUXDEPLOY_DIR to a directory holding it."
    chmod +x "${LD_DIR}/${name}"
}

fetch linuxdeploy-x86_64.AppImage \
    "https://github.com/linuxdeploy/linuxdeploy/releases/download/continuous/linuxdeploy-x86_64.AppImage"
fetch linuxdeploy-plugin-qt-x86_64.AppImage \
    "https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/continuous/linuxdeploy-plugin-qt-x86_64.AppImage"

# linuxdeploy is itself an AppImage and needs FUSE, which containers and CI
# images often lack; extract-and-run sidesteps it.
export APPIMAGE_EXTRACT_AND_RUN=1

if [[ -z "${QMAKE:-}" ]]; then
    QMAKE="$(command -v qmake6 || command -v qmake || true)"
fi
[[ -n "${QMAKE}" ]] || die "no qmake6 on PATH; set QMAKE to your Qt's qmake"
export QMAKE
say "Qt via ${QMAKE}"

# --- build -------------------------------------------------------------------

cmake -S . -B "${BUILD_DIR}" -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DBUILD_WIDGET=ON -DBUILD_BINDINGS=OFF \
      -DQTPYTE_BUILD_APP=ON -DQTPYTE_BUILD_TESTS=OFF \
      -DPYTE_BUILD_TESTS=OFF -DPYTE_BUILD_TOOLS=OFF \
      -DQTPYTE_APP_PACKAGE=ON -DQTPYTE_APP_VERSION="${VERSION}" \
      -DQTPYTE_VT_BACKEND="${VT_BACKEND}" \
      ${PREFIX_PATH:+-DCMAKE_PREFIX_PATH="${PREFIX_PATH}"} >/dev/null
cmake --build "${BUILD_DIR}" --target qtpyte-term -j"$(nproc)"

BIN="${BUILD_DIR}/qtpyte/qtpyte-term"
[[ -x "${BIN}" ]] || die "no ${BIN} after the build"
if [[ "${VT_BACKEND}" == "ghostty" ]]; then
    # linuxdeploy follows the binary's own dependencies, so linking is what
    # puts the library in the AppImage. Linked but unresolved fails here
    # rather than inside linuxdeploy.
    grep -q 'libghostty-vt.so.*=> /' <<<"$(ldd "${BIN}")" \
        || die "qtpyte-term does not link a resolvable libghostty-vt; delete ${BUILD_DIR} and rerun"
fi

# --- AppDir ------------------------------------------------------------------

APPDIR="${ROOT}/AppDir"
say "assembling ${APPDIR}"
rm -rf "${APPDIR}"
mkdir -p "${APPDIR}/usr/bin"
cp "${BIN}" "${APPDIR}/usr/bin/qtpyte-term"

# --- pack --------------------------------------------------------------------

mkdir -p dist
OUT="dist/qtpyte-term-${VERSION}-x86_64.AppImage"
rm -f "${OUT}"
say "running linuxdeploy"
OUTPUT="${OUT}" \
"${LD_DIR}/linuxdeploy-x86_64.AppImage" \
    --appdir "${APPDIR}" \
    --plugin qt \
    --desktop-file packaging/linux/qtpyte-term.desktop \
    --icon-file packaging/linux/qtpyte-term.png \
    --output appimage
[[ -f "${OUT}" ]] || die "linuxdeploy produced no ${OUT}"

# --- verify ------------------------------------------------------------------
#
# Only what can be checked without a display. The AppImage bundles the xcb
# platform plugin and not offscreen; the CI smoke test runs it under Xvfb.

say "verifying"
VERIFY="$(mktemp -d)"
(cd "${VERIFY}" && "${ROOT}/${OUT}" --appimage-extract >/dev/null 2>&1) \
    || die "the AppImage will not extract"
PLUGIN="$(find "${VERIFY}/squashfs-root" -name libqxcb.so | head -1)"
CORE_LIB="$(find "${VERIFY}/squashfs-root/usr/lib" -name 'libghostty-vt.so*' 2>/dev/null | head -1)"
rm -rf "${VERIFY}"
[[ -n "${PLUGIN}" ]] || die "no xcb platform plugin inside the AppImage; it would not start"
if [[ "${VT_BACKEND}" == "ghostty" ]]; then
    [[ -n "${CORE_LIB}" ]] || die "libghostty-vt is not inside the AppImage; it would not start"
    say "libghostty-vt is inside"
fi
say "xcb platform plugin is inside"

[[ "${KEEP_APPDIR}" -eq 1 ]] || rm -rf "${APPDIR}"

ls -lh "${OUT}"
