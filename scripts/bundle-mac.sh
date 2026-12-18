#!/usr/bin/env bash
# scripts/bundle-mac.sh
#
# Packages qtpyte-term, the host application, as qtpyte-term.app deployed with
# macdeployqt, and optionally a dmg.
#
#   scripts/bundle-mac.sh
#   scripts/bundle-mac.sh --ghostty ~/ghostty-vt --dmg
#   scripts/bundle-mac.sh --sign "Developer ID Application: ..."
#
# Writes build-mac/qtpyte/qtpyte-term.app, and with --dmg
# dist/qtpyte-term-<version>-arm64.dmg. The version is the one in
# pyproject.toml.
#
# Options:
#   --ghostty <prefix>  build on libghostty-vt (scripts/build-ghostty-vt.sh
#                       --prefix <prefix>); default pyte. Also
#                       QTPYTE_GHOSTTY_PREFIX.
#   --build-dir <dir>   default build-mac
#   --dmg               also write the dmg
#   --sign <identity>   codesign with this identity; default ad-hoc
#   --sdk <path>        macOS SDK to build against; default: the newest one
#                       this machine's linker can link against (_macsdk.sh)
#
# arm64 only. Qt comes from CMAKE_PREFIX_PATH or qmake6/qmake on PATH, and
# macdeployqt from that same Qt -- a Homebrew macdeployqt over an aqtinstall
# build copies frameworks that do not match the install names in the binary.
#
# MACOSX_DEPLOYMENT_TARGET defaults to 13.0, Qt 6.10's floor. Without it the
# bundle is stamped with the build machine's macOS and refuses older ones.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT}"

BUILD_DIR="build-mac"
SIGN_ID=""
SDK=""
MAKE_DMG=0
GHOSTTY="${QTPYTE_GHOSTTY_PREFIX:-}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --sign) SIGN_ID="$2"; shift 2 ;;
        --sdk) SDK="$2"; shift 2 ;;
        --dmg) MAKE_DMG=1; shift ;;
        --build-dir) BUILD_DIR="$2"; shift 2 ;;
        --ghostty) GHOSTTY="$2"; shift 2 ;;
        -h|--help) sed -n '3,30p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

die() { echo "error: $*" >&2; exit 1; }
say() { echo "==> $*"; }

[[ "$(uname -s)" == "Darwin" ]] || die "macOS only; see bundle-appimage.sh"
export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-13.0}"

# The SDK, chosen by linking rather than by xcrun's default: Command Line
# Tools can carry an SDK newer than their linker (27.0 beside 26.5), and then
# CMake's compiler check dies with "ld: tapi error: malformed file".
. "${ROOT}/scripts/_macsdk.sh"
pick_macos_sdk arm64 "${SDK}" || die "no usable macOS SDK (pass --sdk <path>)"

VERSION="$(sed -n 's/^version = "\([^"]*\)".*/\1/p' pyproject.toml | head -1)"
[[ -n "${VERSION}" ]] || die "could not read the version out of pyproject.toml"

# --- terminal core -----------------------------------------------------------

VT_BACKEND="pyte"
PREFIX_PATH="${CMAKE_PREFIX_PATH:-}"
if [[ -n "${GHOSTTY}" ]]; then
    [[ -f "${GHOSTTY}/lib/cmake/ghostty-vt/ghostty-vt-config.cmake" ]] \
        || die "no libghostty-vt install at ${GHOSTTY} (scripts/build-ghostty-vt.sh --prefix ${GHOSTTY})"
    GHOSTTY="$(cd "${GHOSTTY}" && pwd)"
    VT_BACKEND="ghostty"
    PREFIX_PATH="${GHOSTTY}${PREFIX_PATH:+;${PREFIX_PATH}}"
fi
say "qtpyte-term ${VERSION}, terminal core ${VT_BACKEND}${GHOSTTY:+ (${GHOSTTY})}, macOS >= ${MACOSX_DEPLOYMENT_TARGET}"

# --- build -------------------------------------------------------------------
#
# The build directory is wiped: macdeployqt rewrites install names in place
# and is not reliably idempotent over a bundle it has already deployed.

rm -rf "${BUILD_DIR}"
cmake -S . -B "${BUILD_DIR}" -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_OSX_ARCHITECTURES=arm64 \
      -DCMAKE_OSX_SYSROOT="${SDKROOT}" \
      -DBUILD_WIDGET=ON -DBUILD_BINDINGS=OFF \
      -DQTPYTE_BUILD_APP=ON -DQTPYTE_BUILD_TESTS=OFF \
      -DPYTE_BUILD_TESTS=OFF -DPYTE_BUILD_TOOLS=OFF \
      -DQTPYTE_APP_PACKAGE=ON -DQTPYTE_APP_VERSION="${VERSION}" \
      -DQTPYTE_VT_BACKEND="${VT_BACKEND}" \
      ${PREFIX_PATH:+-DCMAKE_PREFIX_PATH="${PREFIX_PATH}"} >/dev/null
cmake --build "${BUILD_DIR}" --target qtpyte-term -j"$(sysctl -n hw.ncpu)"

APP="${BUILD_DIR}/qtpyte/qtpyte-term.app"
BIN="${APP}/Contents/MacOS/qtpyte-term"
[[ -x "${BIN}" ]] || die "no ${BIN} after the build (QTPYTE_APP_PACKAGE did not make a bundle?)"

# --- macdeployqt -------------------------------------------------------------

MACDEPLOYQT="$(command -v macdeployqt || true)"
if [[ -z "${MACDEPLOYQT}" ]]; then
    for qmake in "${QMAKE:-}" "$(command -v qmake6 || true)" "$(command -v qmake || true)"; do
        [[ -n "${qmake}" ]] || continue
        QTBIN="$("${qmake}" -query QT_INSTALL_BINS 2>/dev/null || true)"
        [[ -n "${QTBIN}" && -x "${QTBIN}/macdeployqt" ]] && { MACDEPLOYQT="${QTBIN}/macdeployqt"; break; }
    done
fi
[[ -n "${MACDEPLOYQT}" ]] || die "macdeployqt not found; put your Qt's bin on PATH"
say "deploying with ${MACDEPLOYQT}"
otool -L "${BIN}" | awk '/QtCore/{print "    linked against: " $1}'
"${MACDEPLOYQT}" "${APP}" -verbose=1

# The terminal core. Linked as @rpath/libghostty-vt.*.dylib and found through
# the build's absolute rpath to the prefix until that is stripped below, so it
# is copied into Contents/Frameworks and the reference pointed there.
if [[ "${VT_BACKEND}" == "ghostty" ]]; then
    REF="$(otool -L "${BIN}" | awk '/libghostty-vt/{print $1; exit}')"
    [[ -n "${REF}" ]] || die "qtpyte-term does not link libghostty-vt -- it was built with pyte"
    NAME="$(basename "${REF}")"
    if [[ ! -e "${APP}/Contents/Frameworks/${NAME}" ]]; then
        SRC_LIB="${GHOSTTY}/lib/${NAME}"
        [[ -e "${SRC_LIB}" ]] || die "no ${SRC_LIB} to bundle"
        say "bundling ${NAME}"
        mkdir -p "${APP}/Contents/Frameworks"
        cp -L "${SRC_LIB}" "${APP}/Contents/Frameworks/${NAME}"
        chmod u+w "${APP}/Contents/Frameworks/${NAME}"
        install_name_tool -id "@rpath/${NAME}" "${APP}/Contents/Frameworks/${NAME}"
    fi
    [[ "${REF}" == "@rpath/${NAME}" ]] || install_name_tool -change "${REF}" "@rpath/${NAME}" "${BIN}"
    say "terminal core: ${NAME} in Contents/Frameworks"
fi

# --- verify ------------------------------------------------------------------
#
# Qt 6.10's macdeployqt leaves @rpath/QtX.framework references and relies on
# an @executable_path/../Frameworks rpath, rather than rewriting each one to
# @executable_path. Either is self-contained. What breaks on another Mac is an
# ABSOLUTE rpath -- the build machine's Qt -- so those are removed, the
# bundle-relative one ensured, and every Qt/core reference checked.

say "verifying"
while read -r rp; do
    [[ -z "${rp}" || "${rp}" == @* ]] && continue
    say "removing absolute rpath ${rp}"
    install_name_tool -delete_rpath "${rp}" "${BIN}"
done < <(otool -l "${BIN}" | awk '/cmd LC_RPATH/{getline; getline; print $2}')

if ! grep -qx '@executable_path/../Frameworks' <<<"$(otool -l "${BIN}" | awk '/cmd LC_RPATH/{getline; getline; print $2}')"; then
    say "adding rpath @executable_path/../Frameworks"
    install_name_tool -add_rpath @executable_path/../Frameworks "${BIN}"
fi

STRAY=""
while read -r ref; do
    case "${ref}" in
        @executable_path/*|@loader_path/*) ;;
        @rpath/*)
            [[ -e "${APP}/Contents/Frameworks/${ref#@rpath/}" ]] || STRAY+="${ref} (not in Contents/Frameworks)"$'\n'
            ;;
        *) STRAY+="${ref}"$'\n' ;;
    esac
done < <(otool -L "${BIN}" | awk '/Qt|libghostty-vt/{print $1}')
if [[ -n "${STRAY}" ]]; then
    printf '%s' "${STRAY}" >&2
    die "the references above still resolve outside the bundle"
fi
say "every Qt reference resolves inside the bundle"

[[ -d "${APP}/Contents/PlugIns/platforms" ]] \
    || die "no platform plugin in the bundle; it would not start on a clean Mac"
say "architecture: $(lipo -archs "${BIN}")"

# --- sign --------------------------------------------------------------------
#
# Last: macdeployqt and install_name_tool both invalidate signatures.

if [[ -n "${SIGN_ID}" ]]; then
    say "signing with ${SIGN_ID}"
    codesign --force --options runtime --timestamp --sign "${SIGN_ID}" --deep "${APP}"
    codesign --verify --deep --strict --verbose=2 "${APP}"
else
    say "ad-hoc signing"
    codesign --force --deep --sign - "${APP}"
fi

# --- dmg ---------------------------------------------------------------------

if [[ "${MAKE_DMG}" -eq 1 ]]; then
    mkdir -p dist
    DMG="dist/qtpyte-term-${VERSION}-arm64.dmg"
    say "writing ${DMG}"
    rm -f "${DMG}"
    # hdiutil intermittently fails "Resource busy" on a freshly built bundle,
    # most often on CI runners where a scanner still has it open. Retried
    # rather than slept on: it usually clears within a few seconds.
    made=0
    for attempt in 1 2 3 4 5; do
        if hdiutil create -volname "qtpyte-term ${VERSION}" -srcfolder "${APP}" -ov -format UDZO "${DMG}"; then
            made=1
            break
        fi
        say "hdiutil failed (attempt ${attempt}/5); retrying"
        rm -f "${DMG}"
        sleep $((attempt * 5))
    done
    [[ "${made}" -eq 1 ]] || die "hdiutil create failed 5 times"
    ls -lh "${DMG}"
fi
