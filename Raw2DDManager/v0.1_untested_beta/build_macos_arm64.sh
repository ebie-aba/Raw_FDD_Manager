#!/usr/bin/env bash
set -euo pipefail

umask 022
WORK_TMP_DIR=""
DIST_TMP_ZIP=""

on_interrupt_mac() {
  exit 130
}
trap on_interrupt_mac INT TERM HUP

wait_on_exit() {
  local exit_code=$?
  trap - EXIT INT TERM HUP
  unset TMPDIR TEMP TMP
  if [ -n "${DIST_TMP_ZIP:-}" ] && [ -e "${DIST_TMP_ZIP}" ]; then
    rm -f "${DIST_TMP_ZIP}" 2>/dev/null || true
  fi
  if [ -n "${WORK_TMP_DIR:-}" ] && [ -e "${WORK_TMP_DIR}" ]; then
    chmod -R u+w "${WORK_TMP_DIR}" 2>/dev/null || true
    rm -rf "${WORK_TMP_DIR}" 2>/dev/null || true
  fi
  echo ""
  if [ "$exit_code" -ne 0 ]; then
    echo "============================================================" >&2
    echo " [ERROR] Build aborted (exit code: ${exit_code})" >&2
    echo "         All temporary build files were removed." >&2
    echo "         Review the error log above." >&2
    echo "============================================================" >&2
  fi
  if [ -t 0 ] || [ -t 1 ]; then
    read -r -p "Press Enter to close... " _ </dev/tty 2>/dev/tty \
      || read -r -p "Press Enter to close... " _ \
      || true
  fi
  exit "$exit_code"
}
trap wait_on_exit EXIT

unset CDPATH
if [ -d "/usr/share/locale/en_US.UTF-8" ]; then
  export LANG=en_US.UTF-8
else
  export LANG=C.UTF-8
fi
unset LC_ALL LC_CTYPE LC_COLLATE LC_NUMERIC LC_TIME LC_MONETARY LC_PAPER LC_NAME LC_ADDRESS LC_TELEPHONE LC_MEASUREMENT LC_IDENTIFICATION
export LC_MESSAGES=C
export LANGUAGE=en
unset TMPDIR TEMP TMP DESTDIR
unset CC CXX CFLAGS CXXFLAGS CPPFLAGS LDFLAGS MAKEFLAGS NINJAFLAGS CMAKE_BUILD_PARALLEL_LEVEL
unset MACOSX_DEPLOYMENT_TARGET SDKROOT
unset CMAKE_GENERATOR CMAKE_GENERATOR_PLATFORM CMAKE_GENERATOR_TOOLSET CMAKE_GENERATOR_INSTANCE CMAKE_TOOLCHAIN_FILE CMAKE_PREFIX_PATH
unset CMAKE_INSTALL_PREFIX CMAKE_C_FLAGS CMAKE_CXX_FLAGS CMAKE_EXE_LINKER_FLAGS CMAKE_SHARED_LINKER_FLAGS CMAKE_MODULE_LINKER_FLAGS
unset PKG_CONFIG_PATH PKG_CONFIG_LIBDIR
unset CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH OBJC_INCLUDE_PATH LIBRARY_PATH
unset DYLD_LIBRARY_PATH DYLD_FALLBACK_LIBRARY_PATH DYLD_FRAMEWORK_PATH DYLD_FALLBACK_FRAMEWORK_PATH DYLD_INSERT_LIBRARIES
unset QTDIR QT_SELECT QT_PLUGIN_PATH QT_QPA_PLATFORM_PLUGIN_PATH QML_IMPORT_PATH QML2_IMPORT_PATH
unset CONDA_PREFIX CONDA_DEFAULT_ENV CONDA_EXE VIRTUAL_ENV PYTHONPATH PYTHONHOME

if [ "${RAW2DD_PRESERVE_PATH:-0}" != "1" ]; then
  if [ -d "/opt/homebrew/bin" ]; then
    export PATH="/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin"
  else
    export PATH="/usr/bin:/bin:/usr/sbin:/sbin"
  fi
elif [ -d "/opt/homebrew/bin" ]; then
  export PATH="/opt/homebrew/bin:${PATH:-}"
fi

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PKG_NAME="Raw2DDManager_v0.1_macOS_arm64_untested_beta"
DIST_DIR_ROOT="${PROJECT_DIR}/dist"
LEGACY_BUILD_DIR="${PROJECT_DIR}/build_mac"
LEGACY_UNPACKED_DIR="${DIST_DIR_ROOT}/${PKG_NAME}"
DIST_ZIP="${DIST_DIR_ROOT}/${PKG_NAME}.zip"

echo "============================================================"
echo " RAW 2DD FDD Block Manager - macOS arm64 Release Build (Untested Beta)"
echo " (Temp Workspace / Ad-Hoc Signed / ditto Release ZIP)"
echo "============================================================"
echo "[Dependency & Toolchain Source URLs]"
echo "  Homebrew : https://brew.sh/"
echo "  CMake    : https://formulae.brew.sh/formula/cmake"
echo "  Ninja    : https://formulae.brew.sh/formula/ninja"
echo "  Qt 6 Base: https://formulae.brew.sh/formula/qtbase"
echo ""

if [ "$(uname -s)" != "Darwin" ]; then
  echo "[ERROR] This build script must be run on macOS." >&2
  exit 1
fi
HW_ARM64="$(sysctl -n hw.optional.arm64 2>/dev/null || echo "0")"
if [ "${HW_ARM64}" != "1" ] && [ "$(uname -m)" != "arm64" ]; then
  echo "[ERROR] This build script targets Apple Silicon (arm64) Macs." >&2
  exit 1
fi

MISSING_PROJ_FILES=()
for _req_proj in \
  "${PROJECT_DIR}/CMakeLists.txt" \
  "${PROJECT_DIR}/src/main.cpp" \
  "${PROJECT_DIR}/include/MainWindow.h" \
  "${PROJECT_DIR}/mac/Info.plist" \
  "${PROJECT_DIR}/LICENSE" \
  "${PROJECT_DIR}/README.md" \
  "${PROJECT_DIR}/MANUAL.md" \
  "${PROJECT_DIR}/licenses/LICENSE.LGPLv3.txt" \
  "${PROJECT_DIR}/licenses/LICENSE.GPLv3.txt" \
  "${PROJECT_DIR}/licenses/THIRD_PARTY_LICENSES.txt"; do
  if [ ! -f "${_req_proj}" ]; then
    MISSING_PROJ_FILES+=("${_req_proj}")
  fi
done
if [ "${#MISSING_PROJ_FILES[@]}" -gt 0 ]; then
  echo "[ERROR] Required project source or license files are missing:" >&2
  for _mp in "${MISSING_PROJ_FILES[@]}"; do
    echo "  - ${_mp}" >&2
  done
  exit 1
fi

if ! command -v cmake >/dev/null 2>&1; then
  echo "[ERROR] cmake not found. Install dependencies with:" >&2
  echo "  brew install cmake ninja qtbase" >&2
  exit 1
fi
for _req_tool in clang++ otool install_name_tool codesign lipo ditto; do
  if ! command -v "${_req_tool}" >/dev/null 2>&1; then
    echo "[ERROR] Xcode / macOS tool (${_req_tool}) not found. Run: xcode-select --install" >&2
    exit 1
  fi
done

DITTO_BIN="/usr/bin/ditto"
if [ "${RAW2DD_PRESERVE_PATH:-0}" = "1" ] && command -v ditto >/dev/null 2>&1; then
  DITTO_BIN="$(command -v ditto)"
elif [ ! -x "${DITTO_BIN}" ]; then
  DITTO_BIN="$(command -v ditto)"
fi

BREW_BIN=""
if [ -x "/opt/homebrew/bin/brew" ]; then
  BREW_BIN="/opt/homebrew/bin/brew"
elif command -v brew >/dev/null 2>&1; then
  BREW_BIN="$(command -v brew)"
fi

QT_PREFIX="${QT_PREFIX:-}"
if [ -z "$QT_PREFIX" ] && [ -n "${BREW_BIN}" ]; then
  for _qt_formula in qtbase qt qt@6; do
    _qt_cand="$(HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_ENV_HINTS=1 "${BREW_BIN}" --prefix "${_qt_formula}" 2>/dev/null || true)"
    if [ -n "${_qt_cand}" ] && [ -d "${_qt_cand}/lib/cmake/Qt6" ]; then
      QT_PREFIX="${_qt_cand}"
      break
    fi
  done
fi

if [ -z "$QT_PREFIX" ] || [ ! -d "$QT_PREFIX" ] || [ ! -d "$QT_PREFIX/lib/cmake/Qt6" ]; then
  echo "[ERROR] Qt 6 (qtbase) CMake package not found. Install with Homebrew or set QT_PREFIX:" >&2
  echo "  brew install cmake ninja qtbase" >&2
  exit 1
fi

QCOCOA_SRC=""
for _rel_plug in \
  "share/qt/plugins/platforms/libqcocoa.dylib" \
  "share/qt6/plugins/platforms/libqcocoa.dylib" \
  "plugins/platforms/libqcocoa.dylib" \
  "lib/qt6/plugins/platforms/libqcocoa.dylib"; do
  if [ -f "${QT_PREFIX}/${_rel_plug}" ]; then
    QCOCOA_SRC="${QT_PREFIX}/${_rel_plug}"
    break
  fi
done
if [ -z "${QCOCOA_SRC}" ]; then
  for _qtpaths in "${QT_PREFIX}/bin/qtpaths6" "${QT_PREFIX}/bin/qtpaths"; do
    if [ -x "${_qtpaths}" ]; then
      _pdir="$("${_qtpaths}" --plugin-dir 2>/dev/null | head -n 1 || true)"
      if [ -n "${_pdir}" ] && [ -f "${_pdir}/platforms/libqcocoa.dylib" ]; then
        QCOCOA_SRC="${_pdir}/platforms/libqcocoa.dylib"
        break
      fi
    fi
  done
fi
if [ -z "${QCOCOA_SRC}" ] || [ ! -f "${QCOCOA_SRC}" ]; then
  echo "[ERROR] Required platform plugin libqcocoa.dylib not found under: ${QT_PREFIX}" >&2
  exit 1
fi

GENERATOR="Unix Makefiles"
if command -v ninja >/dev/null 2>&1; then
  GENERATOR="Ninja"
elif ! command -v make >/dev/null 2>&1; then
  echo "[ERROR] Neither ninja nor make was found. Install ninja with: brew install ninja" >&2
  exit 1
fi

ZLIB_ARGS=()
MACOS_SDK_PATH=""
if command -v xcrun >/dev/null 2>&1; then
  MACOS_SDK_PATH="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)"
fi
if [ -z "${MACOS_SDK_PATH}" ] && [ -d "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk" ]; then
  MACOS_SDK_PATH="/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk"
fi
if [ -n "${MACOS_SDK_PATH}" ] && [ -f "${MACOS_SDK_PATH}/usr/lib/libz.tbd" ] && [ -f "${MACOS_SDK_PATH}/usr/include/zlib.h" ]; then
  ZLIB_ARGS=(
    -DZLIB_LIBRARY="${MACOS_SDK_PATH}/usr/lib/libz.tbd"
    -DZLIB_INCLUDE_DIR="${MACOS_SDK_PATH}/usr/include"
  )
elif [ -f "/usr/lib/libz.dylib" ] && [ -f "/usr/include/zlib.h" ]; then
  ZLIB_ARGS=(
    -DZLIB_LIBRARY="/usr/lib/libz.dylib"
    -DZLIB_INCLUDE_DIR="/usr/include"
  )
elif [ "${RAW2DD_MAC_SKIP_ZLIB_CHECK:-0}" != "1" ]; then
  echo "[ERROR] macOS SDK system zlib (libz.tbd / zlib.h) not found. Install Xcode Command Line Tools:" >&2
  echo "  xcode-select --install" >&2
  exit 1
fi

TMP_BASE="${RAW2DD_TMP_BASE:-/tmp}"
TMP_BASE="${TMP_BASE%/}"
if [ -z "${TMP_BASE}" ] || [ ! -d "${TMP_BASE}" ] || [ ! -w "${TMP_BASE}" ]; then
  echo "[ERROR] No writable temporary directory available (${TMP_BASE:-/tmp})." >&2
  exit 1
fi
TMP_BASE_REAL="$(cd "${TMP_BASE}" && pwd -P)"
WORK_TMP_DIR="$(mktemp -d "${TMP_BASE_REAL}/raw2dd_mac_build.XXXXXXXX")"
if [ -z "${WORK_TMP_DIR}" ] || [ ! -d "${WORK_TMP_DIR}" ]; then
  echo "[ERROR] Failed to create temporary build workspace under: ${TMP_BASE_REAL}" >&2
  exit 1
fi

INNER_TMP_DIR="${WORK_TMP_DIR}/tmp"
mkdir -p "${INNER_TMP_DIR}"
export TMPDIR="${INNER_TMP_DIR}"
export TEMP="${INNER_TMP_DIR}"
export TMP="${INNER_TMP_DIR}"

for _old_path in "${LEGACY_BUILD_DIR}" "${LEGACY_UNPACKED_DIR}"; do
  if [ -e "${_old_path}" ]; then
    chmod -R u+w "${_old_path}" 2>/dev/null || true
    rm -rf "${_old_path}"
  fi
done

SRC_WORK_DIR="${WORK_TMP_DIR}/src"
BUILD_DIR="${WORK_TMP_DIR}/build"
STAGE_ROOT="${WORK_TMP_DIR}/stage"
STAGE_PKG_DIR="${STAGE_ROOT}/${PKG_NAME}"
APP_BUNDLE="${STAGE_PKG_DIR}/Raw2DDManager.app"
TMP_OUT_ZIP="${WORK_TMP_DIR}/${PKG_NAME}.zip"
VERIFY_EXTRACT_DIR="${WORK_TMP_DIR}/verify_zip"

echo "[1/4] Staging source into temporary workspace and building CMake Release target (Qt6: ${QT_PREFIX})..."
mkdir -p "${SRC_WORK_DIR}"
cp -L "${PROJECT_DIR}/CMakeLists.txt" "${SRC_WORK_DIR}/CMakeLists.txt"
cp -RL "${PROJECT_DIR}/include" "${SRC_WORK_DIR}/include"
cp -RL "${PROJECT_DIR}/src" "${SRC_WORK_DIR}/src"
cp -RL "${PROJECT_DIR}/mac" "${SRC_WORK_DIR}/mac"

CMAKE_EXTRA_ARGS=(-DCMAKE_EXE_LINKER_FLAGS="-Wl,-x")
if [ "${RAW2DD_PRESERVE_PATH:-0}" != "1" ]; then
  case "${QT_PREFIX}" in
    /usr/local|/usr/local/*) ;;
    *) CMAKE_EXTRA_ARGS+=(-DCMAKE_IGNORE_PREFIX_PATH="/usr/local") ;;
  esac
  if [ -x "/usr/bin/clang++" ]; then
    CMAKE_EXTRA_ARGS+=(-DCMAKE_CXX_COMPILER="/usr/bin/clang++")
  fi
fi
case "${WORK_TMP_DIR}" in
  *[[:space:]=]*) ;;
  *)
    CMAKE_EXTRA_ARGS+=(-DCMAKE_CXX_FLAGS="-ffile-prefix-map=${WORK_TMP_DIR}=.")
    ;;
esac

cmake -S "${SRC_WORK_DIR}" -B "${BUILD_DIR}" -G "${GENERATOR}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_PREFIX_PATH="${QT_PREFIX}" \
  ${CMAKE_EXTRA_ARGS[@]+"${CMAKE_EXTRA_ARGS[@]}"} \
  ${ZLIB_ARGS[@]+"${ZLIB_ARGS[@]}"}
cmake --build "${BUILD_DIR}" -j"$(sysctl -n hw.ncpu)"

if [ ! -x "${BUILD_DIR}/Raw2DDManager.app/Contents/MacOS/Raw2DDManager" ]; then
  echo "[ERROR] Compiled app bundle executable was not produced: ${BUILD_DIR}/Raw2DDManager.app/Contents/MacOS/Raw2DDManager" >&2
  exit 1
fi

echo "[2/4] Staging .app bundle and minimal Qt6 frameworks / dylibs (otool reachable set)..."
mkdir -p "${STAGE_PKG_DIR}"
cp -a "${BUILD_DIR}/Raw2DDManager.app" "${APP_BUNDLE}"
chmod -R u+w "${APP_BUNDLE}"
chmod 755 "${APP_BUNDLE}/Contents/MacOS/Raw2DDManager"

rm -rf "${APP_BUNDLE}/Contents/PlugIns" "${APP_BUNDLE}/Contents/Frameworks" "${APP_BUNDLE}/Contents/Resources/qml"
mkdir -p "${APP_BUNDLE}/Contents/PlugIns/platforms" "${APP_BUNDLE}/Contents/Frameworks" "${APP_BUNDLE}/Contents/Resources"
cp -L "${QCOCOA_SRC}" "${APP_BUNDLE}/Contents/PlugIns/platforms/libqcocoa.dylib"
chmod 755 "${APP_BUNDLE}/Contents/PlugIns/platforms/libqcocoa.dylib"
install_name_tool -id "@rpath/libqcocoa.dylib" "${APP_BUNDLE}/Contents/PlugIns/platforms/libqcocoa.dylib"

extract_macho_rpaths() {
  (LC_ALL=C otool -arch arm64 -l "$1" 2>/dev/null || true) | awk '
    $1 == "cmd" && $2 == "LC_RPATH" { want = 1; next }
    want && $1 == "path" {
      line = $0
      sub(/^[[:space:]]*path[[:space:]]+/, "", line)
      sub(/[[:space:]]+\(offset [0-9]+\)[[:space:]]*$/, "", line)
      if (length(line) > 0) print line
      want = 0
    }
  '
}

extract_macho_self_id() {
  (LC_ALL=C otool -arch arm64 -D "$1" 2>/dev/null || true) | awk '
    NR == 2 {
      sub(/^[[:space:]]+/, "", $0)
      sub(/[[:space:]]+$/, "", $0)
      if (length($0) > 0) print $0
      exit
    }
  '
}

extract_macho_deps() {
  (LC_ALL=C otool -arch arm64 -L "$1" 2>/dev/null || true) | tail -n +2 | awk '
    /^[[:space:]]+/ {
      line = $0
      sub(/^[[:space:]]+/, "", line)
      sub(/[[:space:]]+\(compatibility version .*\)[[:space:]]*$/, "", line)
      if (length(line) > 0) print line
    }
  '
}

resolve_file_parent_dir_mac() {
  local f="$1" d link_tgt hop=0
  while [ -L "${f}" ] && [ "${hop}" -lt 40 ]; do
    d="$(cd "$(dirname "${f}")" && pwd -P)"
    link_tgt="$(readlink "${f}")"
    case "${link_tgt}" in
      /*) f="${link_tgt}" ;;
      *)  f="${d}/${link_tgt}" ;;
    esac
    hop=$((hop + 1))
  done
  if [ -L "${f}" ]; then
    return 1
  fi
  (cd "$(dirname "${f}")" && pwd -P)
}

resolve_framework_real_root_mac() {
  local src_fw="$1" fw_name="$2" probe="" real_bin_dir="" cand_fw="" _cand_probe
  for _cand_probe in \
    "${src_fw}/Versions/Current/${fw_name}" \
    "${src_fw}/${fw_name}" \
    "${src_fw}/Versions/"*/"${fw_name}"; do
    if [ -e "${_cand_probe}" ]; then
      probe="${_cand_probe}"
      break
    fi
  done
  if [ -n "${probe}" ]; then
    real_bin_dir="$(resolve_file_parent_dir_mac "${probe}")"
    case "${real_bin_dir}" in
      *"/${fw_name}.framework/Versions/"*)
        cand_fw="${real_bin_dir%/Versions/*}"
        ;;
      *"/${fw_name}.framework")
        cand_fw="${real_bin_dir}"
        ;;
    esac
    if [ -n "${cand_fw}" ] && [ -d "${cand_fw}" ]; then
      printf '%s\n' "${cand_fw}"
      return 0
    fi
  fi
  (cd "${src_fw}" && pwd -P)
}

resolve_framework_version_mac() {
  local fw_real="$1" cur_real="" ver=""
  if [ -d "${fw_real}/Versions/Current" ]; then
    cur_real="$(cd "${fw_real}/Versions/Current" && pwd -P)"
    ver="$(basename "${cur_real}")"
  elif [ -L "${fw_real}/Versions/Current" ]; then
    ver="$(readlink "${fw_real}/Versions/Current")"
    ver="${ver%/}"
    ver="$(basename "${ver}")"
  elif [ -d "${fw_real}/Versions/A" ]; then
    ver="A"
  elif [ -d "${fw_real}/Versions" ]; then
    ver="$(ls -1 "${fw_real}/Versions" 2>/dev/null | grep -v '^Current$' | head -n 1 || echo "A")"
  fi
  printf '%s\n' "${ver:-A}"
}

ORIG_EXE_DIR="$(resolve_file_parent_dir_mac "${BUILD_DIR}/Raw2DDManager.app/Contents/MacOS/Raw2DDManager")"
QCOCOA_SRC_DIR="$(resolve_file_parent_dir_mac "${QCOCOA_SRC}")"
SEARCH_DIRS=()

add_search_dir_mac() {
  local raw_dir="$1" loader_dir="${2:-}" cand="" real_dir existing
  [ -n "${raw_dir}" ] || return 0
  case "${raw_dir}" in
    @loader_path)       cand="${loader_dir}" ;;
    @loader_path/*)     [ -n "${loader_dir}" ] && cand="${loader_dir}/${raw_dir#@loader_path/}" ;;
    @executable_path)   cand="${ORIG_EXE_DIR}" ;;
    @executable_path/*) [ -n "${ORIG_EXE_DIR}" ] && cand="${ORIG_EXE_DIR}/${raw_dir#@executable_path/}" ;;
    /*)                 cand="${raw_dir}" ;;
  esac
  [ -n "${cand}" ] && [ -d "${cand}" ] || return 0
  real_dir="$(cd "${cand}" && pwd -P)"
  for existing in ${SEARCH_DIRS[@]+"${SEARCH_DIRS[@]}"}; do
    [ "${existing}" = "${real_dir}" ] && return 0
  done
  SEARCH_DIRS+=("${real_dir}")
}

add_search_dir_mac "${QT_PREFIX}/lib"
while IFS= read -r _rp; do
  add_search_dir_mac "${_rp}" "${ORIG_EXE_DIR}"
done < <(extract_macho_rpaths "${APP_BUNDLE}/Contents/MacOS/Raw2DDManager")
while IFS= read -r _rp; do
  add_search_dir_mac "${_rp}" "${QCOCOA_SRC_DIR}"
done < <(extract_macho_rpaths "${QCOCOA_SRC}")
if [ -d "/opt/homebrew/lib" ]; then
  add_search_dir_mac "/opt/homebrew/lib"
fi
if [ -n "${BREW_BIN}" ]; then
  _brew_pfx="$(HOMEBREW_NO_AUTO_UPDATE=1 HOMEBREW_NO_ENV_HINTS=1 "${BREW_BIN}" --prefix 2>/dev/null || true)"
  if [ -n "${_brew_pfx}" ] && [ "${_brew_pfx}" != "/usr/local" ] && [ -d "${_brew_pfx}/lib" ]; then
    add_search_dir_mac "${_brew_pfx}/lib"
  fi
fi

resolve_framework_dir_mac() {
  local fw_name="$1" raw_dep="$2" loader_src_dir="${3:-}" cand=""
  case "${raw_dep}" in
    /*)
      cand="${raw_dep%.framework/*}.framework"
      ;;
    @loader_path/*)
      if [ -n "${loader_src_dir}" ]; then
        cand="${loader_src_dir}/${raw_dep#@loader_path/}"
        cand="${cand%.framework/*}.framework"
      fi
      ;;
    @executable_path/*)
      if [ -n "${ORIG_EXE_DIR}" ]; then
        cand="${ORIG_EXE_DIR}/${raw_dep#@executable_path/}"
        cand="${cand%.framework/*}.framework"
      fi
      ;;
  esac
  if [ -n "${cand}" ] && [ -d "${cand}" ]; then
    printf '%s\n' "${cand}"
    return 0
  fi
  local sdir
  for sdir in ${SEARCH_DIRS[@]+"${SEARCH_DIRS[@]}"}; do
    if [ -d "${sdir}/${fw_name}.framework" ]; then
      printf '%s\n' "${sdir}/${fw_name}.framework"
      return 0
    fi
  done
  return 1
}

resolve_dylib_path_mac() {
  local raw_dep="$1" loader_src_dir="$2" base cand=""
  base="$(basename "${raw_dep}")"
  case "${raw_dep}" in
    /*)                 cand="${raw_dep}" ;;
    @loader_path/*)     [ -n "${loader_src_dir}" ] && cand="${loader_src_dir}/${raw_dep#@loader_path/}" ;;
    @executable_path/*) [ -n "${ORIG_EXE_DIR}" ] && cand="${ORIG_EXE_DIR}/${raw_dep#@executable_path/}" ;;
  esac
  if [ -n "${cand}" ] && [ -f "${cand}" ]; then
    printf '%s\n' "${cand}"
    return 0
  fi
  if [ -n "${loader_src_dir}" ] && [ -f "${loader_src_dir}/${base}" ]; then
    printf '%s\n' "${loader_src_dir}/${base}"
    return 0
  fi
  local sdir
  for sdir in ${SEARCH_DIRS[@]+"${SEARCH_DIRS[@]}"}; do
    if [ -f "${sdir}/${base}" ]; then
      printf '%s\n' "${sdir}/${base}"
      return 0
    fi
  done
  return 1
}

# Bash 3.2 (/bin/bash) compatible indexed-array BFS queue bundling only reachable deps from Raw2DDManager & libqcocoa.dylib
BFS_BINS=("${APP_BUNDLE}/Contents/MacOS/Raw2DDManager" "${APP_BUNDLE}/Contents/PlugIns/platforms/libqcocoa.dylib")
BFS_SRC_DIRS=("${ORIG_EXE_DIR}" "${QCOCOA_SRC_DIR}")
VISITED_LIST=""

q_idx=0
while [ "${q_idx}" -lt "${#BFS_BINS[@]}" ]; do
  CUR_BIN="${BFS_BINS[${q_idx}]}"
  CUR_SRC_DIR="${BFS_SRC_DIRS[${q_idx}]}"
  q_idx=$((q_idx + 1))

  if printf '%s\n' "${VISITED_LIST}" | grep -Fxq -- "${CUR_BIN}"; then
    continue
  fi
  VISITED_LIST="${VISITED_LIST}${CUR_BIN}"$'\n'

  while IFS= read -r _rpath_cand; do
    add_search_dir_mac "${_rpath_cand}" "${CUR_SRC_DIR}"
  done < <(extract_macho_rpaths "${CUR_BIN}")

  SELF_ID="$(extract_macho_self_id "${CUR_BIN}")"
  while IFS= read -r DEP; do
    [ -n "${DEP}" ] || continue
    [ -n "${SELF_ID}" ] && [ "${DEP}" = "${SELF_ID}" ] && continue
    case "${DEP}" in
      /System/*|/usr/lib/*)
        continue
        ;;
    esac

    if [[ "${DEP}" == *.framework/* ]]; then
      FW_PRE="${DEP%.framework/*}"
      FW_NAME="$(basename "${FW_PRE}")"
      case "${FW_NAME}" in
        QtVirtualKeyboard*|QtQml*|QtQuick*|QtNetwork*|QtPdf*|QtWebEngine*)
          echo "[ERROR] Forbidden or GPL-only framework reference detected: ${CUR_BIN} -> ${FW_NAME}" >&2
          exit 1
          ;;
      esac
      SRC_FW="$(resolve_framework_dir_mac "${FW_NAME}" "${DEP}" "${CUR_SRC_DIR}" || true)"
      if [ -z "${SRC_FW}" ] || [ ! -d "${SRC_FW}" ]; then
        echo "[ERROR] Unable to resolve dependent framework: ${CUR_BIN} -> ${DEP}" >&2
        exit 1
      fi
      SRC_FW_REAL="$(resolve_framework_real_root_mac "${SRC_FW}" "${FW_NAME}")"
      DST_FW="${APP_BUNDLE}/Contents/Frameworks/${FW_NAME}.framework"
      FW_VER="$(resolve_framework_version_mac "${SRC_FW_REAL}")"
      NEW_FW_ID="@rpath/${FW_NAME}.framework/Versions/${FW_VER}/${FW_NAME}"
      DST_FW_BIN="${DST_FW}/Versions/${FW_VER}/${FW_NAME}"

      if [ ! -d "${DST_FW}" ]; then
        cp -a "${SRC_FW_REAL}" "${DST_FW}"
        chmod -R u+w "${DST_FW}"
        /usr/bin/find "${DST_FW}" \( -name "Headers" -o -name "PrivateHeaders" -o -name "Modules" -o -name "_CodeSignature" \) -exec rm -rf {} + 2>/dev/null || true
        /usr/bin/find "${DST_FW}" \( -name "*.prl" -o -name "*_debug*" -o -name ".DS_Store" \) -delete 2>/dev/null || true
        /usr/bin/find "${DST_FW}" -type l ! -exec test -e {} \; -delete 2>/dev/null || true
        /usr/bin/find "${DST_FW}" -path "*/Resources/*" -type f -exec chmod 644 {} + 2>/dev/null || true
        SRC_FW_BIN_DIR="${SRC_FW_REAL}/Versions/${FW_VER}"
        if [ ! -f "${DST_FW_BIN}" ] && [ -f "${DST_FW}/${FW_NAME}" ]; then
          DST_FW_BIN="${DST_FW}/${FW_NAME}"
          NEW_FW_ID="@rpath/${FW_NAME}.framework/${FW_NAME}"
          SRC_FW_BIN_DIR="${SRC_FW_REAL}"
        elif [ ! -d "${SRC_FW_BIN_DIR}" ]; then
          SRC_FW_BIN_DIR="${SRC_FW_REAL}"
        fi
        add_search_dir_mac "$(dirname "${SRC_FW_REAL}")"
        chmod 755 "${DST_FW_BIN}"
        install_name_tool -id "${NEW_FW_ID}" "${DST_FW_BIN}"
        BFS_BINS+=("${DST_FW_BIN}")
        BFS_SRC_DIRS+=("${SRC_FW_BIN_DIR}")
      elif [ ! -f "${DST_FW_BIN}" ] && [ -f "${DST_FW}/${FW_NAME}" ]; then
        NEW_FW_ID="@rpath/${FW_NAME}.framework/${FW_NAME}"
      fi
      install_name_tool -change "${DEP}" "${NEW_FW_ID}" "${CUR_BIN}"
    else
      DEP_BASE="$(basename "${DEP}")"
      case "${DEP_BASE}" in
        libQt*VirtualKeyboard*|libQt*Qml*|libQt*Quick*|libQt*Network*|libQt*Pdf*|libQt*WebEngine*)
          echo "[ERROR] Forbidden or GPL-only library reference detected: ${CUR_BIN} -> ${DEP_BASE}" >&2
          exit 1
          ;;
      esac
      SRC_DYLIB="$(resolve_dylib_path_mac "${DEP}" "${CUR_SRC_DIR}" || true)"
      if [ -z "${SRC_DYLIB}" ] || [ ! -f "${SRC_DYLIB}" ]; then
        echo "[ERROR] Unable to resolve dependent dylib: ${CUR_BIN} -> ${DEP}" >&2
        exit 1
      fi
      DST_DYLIB="${APP_BUNDLE}/Contents/Frameworks/${DEP_BASE}"
      if [ ! -f "${DST_DYLIB}" ]; then
        cp -L "${SRC_DYLIB}" "${DST_DYLIB}"
        chmod 755 "${DST_DYLIB}"
        install_name_tool -id "@rpath/${DEP_BASE}" "${DST_DYLIB}"
        REAL_SRC_DIR="$(resolve_file_parent_dir_mac "${SRC_DYLIB}")"
        BFS_BINS+=("${DST_DYLIB}")
        BFS_SRC_DIRS+=("${REAL_SRC_DIR}")
      fi
      install_name_tool -change "${DEP}" "@rpath/${DEP_BASE}" "${CUR_BIN}"
    fi
  done < <(extract_macho_deps "${CUR_BIN}")
done

sanitize_and_set_rpath_mac() {
  local bin_file="$1" desired_rpath="$2" has_desired=0 rp
  while IFS= read -r rp; do
    [ -n "${rp}" ] || continue
    if [ "${rp}" = "${desired_rpath}" ]; then
      has_desired=1
    else
      install_name_tool -delete_rpath "${rp}" "${bin_file}" 2>/dev/null || true
    fi
  done < <(extract_macho_rpaths "${bin_file}")
  if [ "${has_desired}" -eq 0 ]; then
    install_name_tool -add_rpath "${desired_rpath}" "${bin_file}"
  fi
}

sanitize_and_set_rpath_mac "${APP_BUNDLE}/Contents/MacOS/Raw2DDManager" "@executable_path/../Frameworks"
sanitize_and_set_rpath_mac "${APP_BUNDLE}/Contents/PlugIns/platforms/libqcocoa.dylib" "@loader_path/../../Frameworks"
while IFS= read -r -d '' _fw_dylib; do
  sanitize_and_set_rpath_mac "${_fw_dylib}" "@loader_path"
done < <(/usr/bin/find "${APP_BUNDLE}/Contents/Frameworks" -maxdepth 1 -type f -name "*.dylib" -print0 2>/dev/null)
while IFS= read -r -d '' _fw_dir; do
  _fw_base="$(basename "${_fw_dir}" .framework)"
  _fw_found_ver=0
  for _fw_cand in "${_fw_dir}/Versions/"*/"${_fw_base}"; do
    if [ -f "${_fw_cand}" ] && [ ! -L "${_fw_cand}" ]; then
      sanitize_and_set_rpath_mac "${_fw_cand}" "@loader_path/../../.."
      _fw_found_ver=1
    fi
  done
  if [ "${_fw_found_ver}" -eq 0 ] && [ -f "${_fw_dir}/${_fw_base}" ] && [ ! -L "${_fw_dir}/${_fw_base}" ]; then
    sanitize_and_set_rpath_mac "${_fw_dir}/${_fw_base}" "@loader_path/.."
  fi
done < <(/usr/bin/find "${APP_BUNDLE}/Contents/Frameworks" -maxdepth 1 -type d -name "*.framework" -print0 2>/dev/null)

echo "[3/4] Bundling license / manual documents, normalizing permissions, verifying links, and signing..."
cp -L "${PROJECT_DIR}/LICENSE" "${STAGE_PKG_DIR}/LICENSE"
cp -L "${PROJECT_DIR}/README.md" "${STAGE_PKG_DIR}/README.md"
cp -L "${PROJECT_DIR}/MANUAL.md" "${STAGE_PKG_DIR}/MANUAL.md"
cp -L "${PROJECT_DIR}/LICENSE" "${APP_BUNDLE}/Contents/Resources/LICENSE"

rm -rf "${STAGE_PKG_DIR}/licenses" "${APP_BUNDLE}/Contents/Resources/licenses"
mkdir -p "${STAGE_PKG_DIR}/licenses" "${APP_BUNDLE}/Contents/Resources/licenses"
for _lic_file in LICENSE.LGPLv3.txt LICENSE.GPLv3.txt THIRD_PARTY_LICENSES.txt; do
  cp -L "${PROJECT_DIR}/licenses/${_lic_file}" "${STAGE_PKG_DIR}/licenses/${_lic_file}"
  cp -L "${PROJECT_DIR}/licenses/${_lic_file}" "${APP_BUNDLE}/Contents/Resources/licenses/${_lic_file}"
done

for req_doc in \
  "${STAGE_PKG_DIR}/LICENSE" \
  "${STAGE_PKG_DIR}/README.md" \
  "${STAGE_PKG_DIR}/MANUAL.md" \
  "${STAGE_PKG_DIR}/licenses/LICENSE.LGPLv3.txt" \
  "${STAGE_PKG_DIR}/licenses/LICENSE.GPLv3.txt" \
  "${STAGE_PKG_DIR}/licenses/THIRD_PARTY_LICENSES.txt" \
  "${APP_BUNDLE}/Contents/Resources/LICENSE" \
  "${APP_BUNDLE}/Contents/Resources/licenses/LICENSE.LGPLv3.txt" \
  "${APP_BUNDLE}/Contents/Resources/licenses/LICENSE.GPLv3.txt" \
  "${APP_BUNDLE}/Contents/Resources/licenses/THIRD_PARTY_LICENSES.txt"; do
  if [ ! -f "${req_doc}" ] || [ -L "${req_doc}" ]; then
    echo "[ERROR] Failed to bundle required document: ${req_doc}" >&2
    exit 1
  fi
done

QTCORE_BIN=""
for _qc_cand in \
  "${APP_BUNDLE}/Contents/Frameworks/QtCore.framework/Versions/Current/QtCore" \
  "${APP_BUNDLE}/Contents/Frameworks/QtCore.framework/Versions/A/QtCore" \
  "${APP_BUNDLE}/Contents/Frameworks/QtCore.framework/Versions/"*/"QtCore" \
  "${APP_BUNDLE}/Contents/Frameworks/QtCore.framework/QtCore"; do
  if [ -f "${_qc_cand}" ]; then
    QTCORE_BIN="${_qc_cand}"
    break
  fi
done
if [ -n "${QTCORE_BIN}" ] && [ -f "${QTCORE_BIN}" ] && command -v vtool >/dev/null 2>&1 && [ -x "/usr/libexec/PlistBuddy" ]; then
  QT_MINOS="$( (vtool -arch arm64 -show-build "${QTCORE_BIN}" 2>/dev/null || vtool -show-build "${QTCORE_BIN}" 2>/dev/null || true) | awk '/minos/ && !found {print $2; found=1}' )"
  CUR_MINOS="$(/usr/libexec/PlistBuddy -c "Print :LSMinimumSystemVersion" "${APP_BUNDLE}/Contents/Info.plist" 2>/dev/null || echo "13.0")"
  if [ -n "${QT_MINOS}" ] && awk -v qt="${QT_MINOS}" -v cur="${CUR_MINOS}" '
    BEGIN {
      nq = split(qt, qa, "."); nc = split(cur, ca, "."); m = (nq > nc) ? nq : nc;
      for (i = 1; i <= m; i++) {
        qv = (i <= nq) ? (qa[i] + 0) : 0; cv = (i <= nc) ? (ca[i] + 0) : 0;
        if (qv > cv) exit 0;
        if (qv < cv) exit 1;
      }
      exit 1;
    }'; then
    /usr/libexec/PlistBuddy -c "Set :LSMinimumSystemVersion ${QT_MINOS}" "${APP_BUNDLE}/Contents/Info.plist" 2>/dev/null || true
  fi
fi

cat > "${APP_BUNDLE}/Contents/Resources/qt.conf" << "QTCONF"
[Paths]
Plugins = PlugIns
QTCONF
if [ ! -f "${APP_BUNDLE}/Contents/Resources/qt.conf" ]; then
  echo "[ERROR] Failed to generate Contents/Resources/qt.conf." >&2
  exit 1
fi

for _req_fw in QtCore QtGui QtWidgets; do
  if [ ! -d "${APP_BUNDLE}/Contents/Frameworks/${_req_fw}.framework" ]; then
    echo "[ERROR] Required framework ${_req_fw}.framework is missing from bundle." >&2
    exit 1
  fi
done
if [ ! -f "${APP_BUNDLE}/Contents/PlugIns/platforms/libqcocoa.dylib" ]; then
  echo "[ERROR] Required platform plugin libqcocoa.dylib is missing from bundle." >&2
  exit 1
fi

APP_BUNDLE_REAL="$(cd "${APP_BUNDLE}" && pwd -P)"
BAD_SYMLINKS=""
while IFS= read -r -d '' SYM_PATH; do
  SYM_TGT="$(readlink "${SYM_PATH}" 2>/dev/null || true)"
  case "${SYM_TGT}" in
    ""|/*)
      BAD_SYMLINKS="${BAD_SYMLINKS}${SYM_PATH} -> absolute or empty target (${SYM_TGT})"$'\n'
      continue
      ;;
  esac
  if [ ! -e "${SYM_PATH}" ]; then
    BAD_SYMLINKS="${BAD_SYMLINKS}${SYM_PATH} -> dangling target (${SYM_TGT})"$'\n'
    continue
  fi
  if [ -d "${SYM_PATH}" ]; then
    RESOLVED_SYM_DIR="$(cd "${SYM_PATH}" && pwd -P)"
  else
    RESOLVED_SYM_DIR="$(resolve_file_parent_dir_mac "${SYM_PATH}" || true)"
  fi
  case "${RESOLVED_SYM_DIR}" in
    "${APP_BUNDLE_REAL}"|"${APP_BUNDLE_REAL}/"*) ;;
    *)
      BAD_SYMLINKS="${BAD_SYMLINKS}${SYM_PATH} -> escapes app bundle (${RESOLVED_SYM_DIR})"$'\n'
      ;;
  esac
done < <(/usr/bin/find "${STAGE_PKG_DIR}" -type l -print0 2>/dev/null)

if [ -n "${BAD_SYMLINKS}" ]; then
  echo "[ERROR] External or dangling symbolic links detected in package:" >&2
  printf '%s' "${BAD_SYMLINKS}" >&2
  exit 1
fi

is_mandatory_macho_path_mac() {
  local f="$1" fw_root fw_sub fw_name fw_dot fw_rest
  case "${f}" in
    "${APP_BUNDLE}/Contents/MacOS/"*|*.dylib|*.so)
      return 0
      ;;
    "${APP_BUNDLE}/Contents/Frameworks/"*.framework/*)
      fw_root="${APP_BUNDLE}/Contents/Frameworks/"
      fw_sub="${f:${#fw_root}}"
      fw_name="${fw_sub%%.framework/*}"
      fw_dot="${fw_name}.framework/"
      fw_rest="${fw_sub:${#fw_dot}}"
      case "${fw_rest}" in
        "${fw_name}"|Versions/*/"${fw_name}")
          return 0
          ;;
      esac
      ;;
  esac
  return 1
}

is_macho_regular_file_mac() {
  local f="$1" fdesc=""
  [ -f "${f}" ] && [ ! -L "${f}" ] || return 1
  if command -v file >/dev/null 2>&1; then
    fdesc="$(LC_ALL=C file -b "${f}" 2>/dev/null || true)"
  elif [ -x "/usr/bin/file" ]; then
    fdesc="$(LC_ALL=C /usr/bin/file -b "${f}" 2>/dev/null || true)"
  fi
  case "${fdesc}" in
    *Mach-O*) return 0 ;;
  esac
  if [ -n "$(LC_ALL=C lipo -archs "${f}" 2>/dev/null || true)" ]; then
    return 0
  fi
  return 1
}

# Normalize directory (0755) and regular file (0755 for Mach-O, 0644 for non-Mach-O) modes before signing & ditto
/usr/bin/find "${STAGE_PKG_DIR}" -name ".DS_Store" -delete 2>/dev/null || true
/usr/bin/find "${STAGE_PKG_DIR}" -type d -exec chmod 755 {} +
while IFS= read -r -d '' _reg_file; do
  [ -L "${_reg_file}" ] && continue
  if is_mandatory_macho_path_mac "${_reg_file}" || is_macho_regular_file_mac "${_reg_file}"; then
    chmod 755 "${_reg_file}"
  else
    chmod 644 "${_reg_file}"
  fi
done < <(/usr/bin/find "${STAGE_PKG_DIR}" -type f -print0 2>/dev/null)

# Extracted into top-level functions to avoid the macOS /bin/bash (GNU Bash 3.2) parser bug
# where `case ... pattern)` inside double-quoted `"$( ... )"` prematurely closes `$(` at `)`.
check_bundled_macho_deps_mac() {
  local bin_file="$1" self_id="${2:-}" dep="" rel_target=""
  extract_macho_deps "${bin_file}" | while IFS= read -r dep; do
    [ -n "${dep}" ] || continue
    [ -n "${self_id}" ] && [ "${dep}" = "${self_id}" ] && continue
    case "${dep}" in
      (/System/*|/usr/lib/*) ;;
      (@rpath/*)
        rel_target="${dep#@rpath/}"
        if [ ! -f "${APP_BUNDLE}/Contents/Frameworks/${rel_target}" ]; then
          printf '%s -> missing bundled target %s\n' "${bin_file}" "${dep}"
        fi
        ;;
      (*)
        printf '%s -> %s\n' "${bin_file}" "${dep}"
        ;;
    esac
  done
  return 0
}

check_bundled_macho_rpaths_mac() {
  local bin_file="$1" rp=""
  extract_macho_rpaths "${bin_file}" | while IFS= read -r rp; do
    case "${rp}" in
      (@executable_path|@executable_path/*|@loader_path|@loader_path/*|"") ;;
      (*)
        printf '%s (LC_RPATH) -> %s\n' "${bin_file}" "${rp}"
        ;;
    esac
  done
  return 0
}

LEAKED_REFS=""
while IFS= read -r -d '' BIN_FILE; do
  [ -L "${BIN_FILE}" ] && continue
  if ! is_mandatory_macho_path_mac "${BIN_FILE}" && ! is_macho_regular_file_mac "${BIN_FILE}"; then
    continue
  fi
  BIN_ARCHS="$(LC_ALL=C lipo -archs "${BIN_FILE}" 2>/dev/null || true)"
  if ! printf '%s\n' "${BIN_ARCHS}" | grep -Eq '(^|[[:space:]])arm64($|[[:space:]])'; then
    LEAKED_REFS="${LEAKED_REFS}${BIN_FILE} (missing arm64 slice: ${BIN_ARCHS:-not-macho})"$'\n'
    continue
  fi
  SELF_ID="$(extract_macho_self_id "${BIN_FILE}")"
  if [ -n "${SELF_ID}" ]; then
    case "${SELF_ID}" in
      (@rpath/*) ;;
      (*) LEAKED_REFS="${LEAKED_REFS}${BIN_FILE} (LC_ID_DYLIB) -> ${SELF_ID}"$'\n' ;;
    esac
  fi
  BAD_DEPS="$(check_bundled_macho_deps_mac "${BIN_FILE}" "${SELF_ID}")"
  [ -n "${BAD_DEPS}" ] && LEAKED_REFS="${LEAKED_REFS}${BAD_DEPS}"$'\n'
  BAD_RPATHS="$(check_bundled_macho_rpaths_mac "${BIN_FILE}")"
  [ -n "${BAD_RPATHS}" ] && LEAKED_REFS="${LEAKED_REFS}${BAD_RPATHS}"$'\n'
done < <(/usr/bin/find "${APP_BUNDLE}/Contents/MacOS" "${APP_BUNDLE}/Contents/Frameworks" "${APP_BUNDLE}/Contents/PlugIns" -type f -print0 2>/dev/null)

if [ -n "${LEAKED_REFS}" ]; then
  echo "[ERROR] Unresolved or host-absolute Mach-O references remain in app bundle:" >&2
  printf '%s' "${LEAKED_REFS}" >&2
  exit 1
fi

xattr -cr "${STAGE_PKG_DIR}" 2>/dev/null || true
while IFS= read -r -d '' _cs_target; do
  if is_mandatory_macho_path_mac "${_cs_target}" || is_macho_regular_file_mac "${_cs_target}"; then
    codesign --force --sign - "${_cs_target}" || exit 1
  fi
done < <(/usr/bin/find "${APP_BUNDLE}/Contents/PlugIns" -type f -print0)
while IFS= read -r -d '' _cs_fw; do
  while IFS= read -r -d '' _cs_nested; do
    if ! is_mandatory_macho_path_mac "${_cs_nested}" && is_macho_regular_file_mac "${_cs_nested}"; then
      codesign --force --sign - "${_cs_nested}" || exit 1
    fi
    case "${_cs_nested}" in
      *.dylib|*.so)
        codesign --force --sign - "${_cs_nested}" || exit 1
        ;;
    esac
  done < <(/usr/bin/find "${_cs_fw}" -type f -print0)
  codesign --force --sign - "${_cs_fw}" || exit 1
done < <(/usr/bin/find "${APP_BUNDLE}/Contents/Frameworks" -maxdepth 1 -type d -name "*.framework" -print0)
while IFS= read -r -d '' _cs_target; do
  codesign --force --sign - "${_cs_target}" || exit 1
done < <(/usr/bin/find "${APP_BUNDLE}/Contents/Frameworks" -maxdepth 1 -type f -name "*.dylib" -print0)
codesign --force --sign - "${APP_BUNDLE}"
codesign --verify --deep --strict "${APP_BUNDLE}"

echo "[4/4] Creating release ZIP archive via ditto (preserving symlinks & signatures) and cleaning temp files..."
"${DITTO_BIN}" -c -k --sequesterRsrc --keepParent "${STAGE_PKG_DIR}" "${TMP_OUT_ZIP}"
if [ ! -f "${TMP_OUT_ZIP}" ] || [ ! -s "${TMP_OUT_ZIP}" ]; then
  echo "[ERROR] ditto failed to create release ZIP archive: ${TMP_OUT_ZIP}" >&2
  exit 1
fi

mkdir -p "${VERIFY_EXTRACT_DIR}"
"${DITTO_BIN}" -x -k "${TMP_OUT_ZIP}" "${VERIFY_EXTRACT_DIR}"
VERIFY_APP="${VERIFY_EXTRACT_DIR}/${PKG_NAME}/Raw2DDManager.app"
if [ ! -x "${VERIFY_APP}/Contents/MacOS/Raw2DDManager" ]; then
  echo "[ERROR] Round-trip ZIP verification failed: executable missing or non-executable in extracted archive." >&2
  exit 1
fi
for _v_doc in \
  "${VERIFY_EXTRACT_DIR}/${PKG_NAME}/LICENSE" \
  "${VERIFY_EXTRACT_DIR}/${PKG_NAME}/README.md" \
  "${VERIFY_EXTRACT_DIR}/${PKG_NAME}/MANUAL.md" \
  "${VERIFY_EXTRACT_DIR}/${PKG_NAME}/licenses/LICENSE.LGPLv3.txt" \
  "${VERIFY_EXTRACT_DIR}/${PKG_NAME}/licenses/LICENSE.GPLv3.txt" \
  "${VERIFY_EXTRACT_DIR}/${PKG_NAME}/licenses/THIRD_PARTY_LICENSES.txt" \
  "${VERIFY_APP}/Contents/Resources/LICENSE" \
  "${VERIFY_APP}/Contents/Resources/licenses/LICENSE.LGPLv3.txt" \
  "${VERIFY_APP}/Contents/Resources/licenses/LICENSE.GPLv3.txt" \
  "${VERIFY_APP}/Contents/Resources/licenses/THIRD_PARTY_LICENSES.txt" \
  "${VERIFY_APP}/Contents/Resources/qt.conf"; do
  if [ ! -f "${_v_doc}" ]; then
    echo "[ERROR] Round-trip ZIP verification failed: missing document ${_v_doc}" >&2
    exit 1
  fi
done
codesign --verify --deep --strict "${VERIFY_APP}"

mkdir -p "${DIST_DIR_ROOT}"
DIST_TMP_ZIP="${DIST_DIR_ROOT}/.${PKG_NAME}.zip.tmp.$$"
cp -f "${TMP_OUT_ZIP}" "${DIST_TMP_ZIP}"
if [ ! -f "${DIST_TMP_ZIP}" ] || [ ! -s "${DIST_TMP_ZIP}" ]; then
  echo "[ERROR] Failed to stage output ZIP archive in: ${DIST_DIR_ROOT}" >&2
  exit 1
fi
if ! mv -f "${DIST_TMP_ZIP}" "${DIST_ZIP}" 2>/dev/null; then
  rm -f "${DIST_ZIP}"
  mv -f "${DIST_TMP_ZIP}" "${DIST_ZIP}"
fi
DIST_TMP_ZIP=""
if [ ! -f "${DIST_ZIP}" ] || [ ! -s "${DIST_ZIP}" ]; then
  echo "[ERROR] Failed to write output ZIP archive to: ${DIST_ZIP}" >&2
  exit 1
fi

unset TMPDIR TEMP TMP
chmod -R u+w "${WORK_TMP_DIR}" 2>/dev/null || true
rm -rf "${WORK_TMP_DIR}"
if [ -e "${WORK_TMP_DIR}" ]; then
  echo "[ERROR] Failed to delete temporary build directory: ${WORK_TMP_DIR}" >&2
  exit 1
fi
WORK_TMP_DIR=""

echo ""
echo "============================================================"
echo " [OK] macOS (Apple Silicon / arm64) Release Build Completed"
echo " Temporary build files: deleted"
echo " Output ZIP           : ${DIST_ZIP}"
echo " Note: Extract the ZIP on the target Mac; before first launch, run:"
echo "   xattr -cr ./Raw2DDManager.app"
echo " Then grant Full Disk Access to Raw2DDManager.app in System Settings"
echo " (if replacing an older build, remove and re-add it; see MANUAL.md)."
echo "============================================================"
