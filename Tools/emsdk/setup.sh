#!/usr/bin/env bash
# Provision the engine's pinned Emscripten SDK for wasm builds.
#
# Installs emsdk into Tools/emsdk/emsdk/ (gitignored) and activates the pinned
# version. Idempotent: re-running verifies the pin and exits fast.
#
# Usage:
#   ./Tools/emsdk/setup.sh            # install + activate the pin
#   source ./Tools/emsdk/setup.sh     # same, then exports EMSDK and PATH (and on Windows
#                                     # EMSDK_PYTHON) into the calling shell for the wasm-* presets
#
# Pin rationale: 6.0.5 is the engine's probed-good version (emdawnwebgpu +
# contrib.glfw3 + pthreads + ASYNCIFY all verified). Phase 5 embeds Mono via
# .NET 11 wasm-tools, whose dotnet/emsdk pin is 5.0.6->6.0.2; re-aligning the
# engine pin to the .NET-shipped emscripten is a Phase 5 concern, not this
# script's.

GE_EMSDK_VERSION="6.0.5"
GE_EMSDK_REPO="https://github.com/emscripten-core/emsdk.git"

# Windows: emcc.exe starts the Python that EMSDK_PYTHON names. When the caller names none,
# use the SDK's own; the wasm triplets pass EMSDK_PYTHON on to vcpkg's port builds.
# The newest version folder wins: an older SDK's Python stays beside it after the pin moves.
_ge_emsdk_select_python() {
    [[ -n "${EMSDK_PYTHON:-}" ]] && return 0
    local newest
    newest="$(ls "$1/python" 2>/dev/null | sort -V | tail -n 1)"
    if [[ -n "${newest}" && -f "$1/python/${newest}/python.exe" ]]; then
        export EMSDK_PYTHON="$1/python/${newest}/python.exe"
    fi
    return 0
}

# Writes the version line of `emcc --version` ($1) into the variable named $2. Fails with the
# fix when emcc does not run, so a broken toolchain never reads as another version. $3 is the
# EMSDK_PYTHON the caller set (empty for none), $4 the SDK folder.
_ge_emsdk_emcc_version() {
    local output
    if ! output="$("$1" --version 2>&1)"; then
        echo "emsdk: '$1 --version' failed:" >&2
        echo "${output}" | head -5 >&2
        if [[ -n "$3" ]]; then
            echo "emsdk: emcc runs on the Python that EMSDK_PYTHON names ('$3')." \
                 "Fix: unset EMSDK_PYTHON, or set it to a Python 3 program file, then run this script again." >&2
        else
            echo "emsdk: the SDK in '$4' does not run. Fix: delete that folder, then run this script again." >&2
        fi
        return 1
    fi
    # The first lines can be emcc's sanity-check notes on stderr.
    printf -v "$2" '%s' "$(grep -m1 '^emcc' <<< "${output}")"
}

_ge_emsdk_main() {
    local scriptDir
    scriptDir="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
    local installDir="${scriptDir}/emsdk"
    local callerPython="${EMSDK_PYTHON:-}"

    if [[ ! -d "${installDir}/.git" ]]; then
        echo "emsdk: cloning ${GE_EMSDK_REPO} -> ${installDir}"
        git clone --depth 1 "${GE_EMSDK_REPO}" "${installDir}" || return 1
    fi

    _ge_emsdk_select_python "${installDir}"
    local emcc="${installDir}/upstream/emscripten/emcc"
    local haveVersion="" versionLine=""
    if [[ -x "${emcc}" ]]; then
        _ge_emsdk_emcc_version "${emcc}" versionLine "${callerPython}" "${installDir}" || return 1
        haveVersion="$(sed -n 's/^emcc[^0-9]*\([0-9][0-9.]*\).*/\1/p' <<< "${versionLine}")"
    fi

    if [[ "${haveVersion}" != "${GE_EMSDK_VERSION}" ]]; then
        echo "emsdk: installing + activating ${GE_EMSDK_VERSION} (have: '${haveVersion:-none}')"
        # The pinned release tag must be visible to a shallow clone.
        git -C "${installDir}" fetch --depth 1 origin main && git -C "${installDir}" checkout FETCH_HEAD -- . 2>/dev/null
        (cd "${installDir}" && ./emsdk install "${GE_EMSDK_VERSION}" && ./emsdk activate "${GE_EMSDK_VERSION}") || return 1
    else
        # Activation state (.emscripten config) can lag the installed toolchain
        # when several versions are installed side by side; re-activate cheaply.
        (cd "${installDir}" && ./emsdk activate "${GE_EMSDK_VERSION}" >/dev/null) || return 1
    fi

    echo "emsdk: ${GE_EMSDK_VERSION} ready at ${installDir}"
    export EMSDK="${installDir}"
    export PATH="${installDir}:${installDir}/upstream/emscripten:${PATH}"
    _ge_emsdk_select_python "${installDir}"
    _ge_emsdk_emcc_version "${emcc}" versionLine "${callerPython}" "${installDir}" || return 1
    echo "${versionLine}"
}

_ge_emsdk_main
_ge_emsdk_status=$?
# Sourced: keep the exports and return the status, so `source ... && cmake` stops on a failure.
if (return 0 2>/dev/null); then
    return ${_ge_emsdk_status}
fi
exit ${_ge_emsdk_status}
