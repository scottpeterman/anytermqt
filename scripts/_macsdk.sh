# scripts/_macsdk.sh
#
# Sourced on macOS by env.sh and bundle-mac.sh. Defines pick_macos_sdk, which
# exports SDKROOT as the newest installed macOS SDK this machine's linker can
# actually link against. CMake initialises CMAKE_OSX_SYSROOT from SDKROOT, and
# xcrun honours it, so everything downstream -- the app build, the wheel build
# through scikit-build-core -- agrees on one SDK.
#
# WHY LINKING AND NOT xcrun. Command Line Tools can carry an SDK newer than its
# own linker understands -- MacOSX27.0.sdk beside MacOSX26.5.sdk, with xcrun
# defaulting to 27 -- and then every link fails with
#     ld: tapi error: malformed file ... libSystem.tbd: unknown architecture
# starting with CMake's "Check for working C compiler". The 27 SDK compiles
# fine; only the link reads libSystem.tbd. So each SDK, newest first, links a
# trivial program, and the first that links wins. Same approach as anydebugqt.
#
#   pick_macos_sdk [arch] [sdk]
#     arch  default: uname -m
#     sdk   use this SDK (still checked); default: also $QTPYTE_MACOS_SDK
#
# An SDKROOT already in the environment is respected, but checked the same way.

_macsdk_links() {
    local sdk="$1" arch="$2" tmp
    tmp="$(mktemp -d)"
    printf 'int main(void){return 0;}\n' > "${tmp}/t.c"
    if xcrun clang -isysroot "${sdk}" -arch "${arch}" "${tmp}/t.c" -o "${tmp}/t" >/dev/null 2>&1; then
        rm -rf "${tmp}"; return 0
    fi
    rm -rf "${tmp}"; return 1
}

pick_macos_sdk() {
    local arch="${1:-$(uname -m)}"
    local want="${2:-${QTPYTE_MACOS_SDK:-${SDKROOT:-}}}"
    local sdk="" d c v sorted

    if [ -n "${want}" ]; then
        if [ ! -d "${want}" ]; then
            echo "[sdk] ${want}: no such SDK directory" >&2; return 1
        fi
        if ! _macsdk_links "${want}" "${arch}"; then
            echo "[sdk] ${want} cannot link a trivial ${arch} program with this linker" >&2; return 1
        fi
        sdk="${want}"
    else
        local -a candidates
        candidates=()
        for d in /Library/Developer/CommandLineTools/SDKs \
                 "$(xcode-select -p 2>/dev/null)/Platforms/MacOSX.platform/Developer/SDKs"; do
            [ -d "${d}" ] || continue
            for c in "${d}"/MacOSX[0-9]*.sdk; do
                [ -d "${c}" ] && candidates+=("${c}")
            done
        done
        c="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)"
        [ -n "${c}" ] && candidates+=("${c}")
        if [ ${#candidates[@]} -eq 0 ]; then
            echo "[sdk] no macOS SDK found; install the Command Line Tools: xcode-select --install" >&2
            return 1
        fi
        # Newest first by the version in the (resolved) name; sort -V so 26.10
        # sorts above 26.5. Duplicates (MacOSX.sdk symlinks) collapse.
        sorted="$(for c in "${candidates[@]}"; do
                      v="$(basename "$(cd "${c}" && pwd -P)" .sdk)"; v="${v#MacOSX}"
                      echo "${v:-0} $(cd "${c}" && pwd -P)"
                  done | sort -Vr -k1,1 | awk '!seen[$2]++ {print $2}')"
        while read -r c; do
            [ -n "${c}" ] || continue
            if _macsdk_links "${c}" "${arch}"; then sdk="${c}"; break; fi
            echo "[sdk] skipping $(basename "${c}"): this linker cannot link against it"
        done <<<"${sorted}"
        if [ -z "${sdk}" ]; then
            echo "[sdk] none of the installed SDKs can link a trivial ${arch} program:" >&2
            printf '[sdk]   %s\n' ${sorted} >&2
            echo "[sdk] The Command Line Tools may need reinstalling." >&2
            return 1
        fi
    fi

    SDKROOT="$(cd "${sdk}" && pwd -P)"
    export SDKROOT
    echo "[sdk] ${SDKROOT}"
}
