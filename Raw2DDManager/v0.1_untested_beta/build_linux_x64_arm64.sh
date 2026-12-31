#!/usr/bin/env bash
set -euo pipefail

umask 022
WORK_TMP_DIR=""
DIST_TMP_ZIP=""

on_interrupt_linux() {
  exit 130
}
trap on_interrupt_linux INT TERM HUP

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
unset LC_ALL LC_CTYPE LC_COLLATE LC_NUMERIC LC_TIME LC_MONETARY LC_PAPER LC_NAME LC_ADDRESS LC_TELEPHONE LC_MEASUREMENT LC_IDENTIFICATION
export LANG=C.UTF-8
export LC_MESSAGES=C
export LANGUAGE=en
unset TMPDIR TEMP TMP DESTDIR
unset CC CXX CFLAGS CXXFLAGS CPPFLAGS LDFLAGS MAKEFLAGS NINJAFLAGS CMAKE_BUILD_PARALLEL_LEVEL
unset CMAKE_GENERATOR CMAKE_GENERATOR_PLATFORM CMAKE_GENERATOR_TOOLSET CMAKE_GENERATOR_INSTANCE CMAKE_TOOLCHAIN_FILE CMAKE_PREFIX_PATH
unset CMAKE_INSTALL_PREFIX CMAKE_C_FLAGS CMAKE_CXX_FLAGS CMAKE_EXE_LINKER_FLAGS CMAKE_SHARED_LINKER_FLAGS CMAKE_MODULE_LINKER_FLAGS
unset PKG_CONFIG_PATH PKG_CONFIG_LIBDIR
unset LD_LIBRARY_PATH LD_PRELOAD LD_RUN_PATH LIBRARY_PATH CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH OBJC_INCLUDE_PATH
unset QTDIR QT_SELECT QT_PLUGIN_PATH QT_QPA_PLATFORM_PLUGIN_PATH QML_IMPORT_PATH QML2_IMPORT_PATH
unset CONDA_PREFIX CONDA_DEFAULT_ENV CONDA_EXE VIRTUAL_ENV PYTHONPATH PYTHONHOME
if [ "${RAW2DD_PRESERVE_PATH:-0}" != "1" ]; then
  export PATH="/usr/bin:/bin:/usr/sbin:/sbin"
fi

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ "$(uname -s)" != "Linux" ]; then
  echo "[ERROR] This build script must be run on Linux." >&2
  exit 1
fi

ARCH_RAW="$(uname -m)"
case "$ARCH_RAW" in
  x86_64|amd64)
    LINUX_ARCH="x64"
    DEFAULT_TRIPLET="x86_64-linux-gnu"
    ;;
  aarch64|arm64)
    LINUX_ARCH="arm64"
    DEFAULT_TRIPLET="aarch64-linux-gnu"
    ;;
  *)
    echo "[ERROR] Unsupported host architecture: ${ARCH_RAW} (supported: x86_64, aarch64)." >&2
    exit 1
    ;;
esac

PKG_NAME="Raw2DDManager_v0.1_Linux_${LINUX_ARCH}_untested_beta"
DIST_DIR_ROOT="${PROJECT_DIR}/dist"
LEGACY_BUILD_DIR="${PROJECT_DIR}/build"
LEGACY_UNPACKED_DIR="${DIST_DIR_ROOT}/${PKG_NAME}"
DIST_ZIP="${DIST_DIR_ROOT}/${PKG_NAME}.zip"

echo "============================================================"
echo " RAW 2DD FDD Block Manager - Linux Release Build (${LINUX_ARCH} / Untested Beta)"
echo " (Host Direct Build / Temp Workspace / Release ZIP Output)"
echo "============================================================"
echo "[Dependency & Package Source URLs]"
echo "  Ubuntu Packages : https://packages.ubuntu.com/noble/"
echo "  Qt 6 Official   : https://download.qt.io/official_releases/qt/"
APT_REPO_URLS="$(grep -hE "^(URIs:|deb )" /etc/apt/sources.list /etc/apt/sources.list.d/* 2>/dev/null | head -n 6 | sed "s/^/  APT Repo        : /" || true)"
if [ -n "${APT_REPO_URLS}" ]; then
  printf '%s\n' "${APT_REPO_URLS}"
fi
echo ""

MISSING_PROJ_FILES=()
for _req_proj in \
  "${PROJECT_DIR}/CMakeLists.txt" \
  "${PROJECT_DIR}/src/main.cpp" \
  "${PROJECT_DIR}/include/MainWindow.h" \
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

APT_INSTALL_HINT="sudo apt update && sudo apt install -y build-essential cmake ninja-build qt6-base-dev qt6-base-dev-tools qt6-wayland libgl1-mesa-dev libxcb-cursor0 zlib1g-dev python3"

MISSING_ITEMS=()
for _req_cmd in g++ gcc cmake readelf ldd find python3; do
  if ! command -v "${_req_cmd}" >/dev/null 2>&1; then
    MISSING_ITEMS+=("command: ${_req_cmd}")
  fi
done

GENERATOR="Unix Makefiles"
if command -v ninja >/dev/null 2>&1; then
  GENERATOR="Ninja"
elif ! command -v make >/dev/null 2>&1; then
  MISSING_ITEMS+=("build tool: ninja or make")
fi

MULTIARCH_TRIPLET="$(dpkg-architecture -qDEB_HOST_MULTIARCH 2>/dev/null || true)"
if [ -z "${MULTIARCH_TRIPLET}" ]; then
  MULTIARCH_TRIPLET="${DEFAULT_TRIPLET}"
fi

QT_CMAKE_PREFIX=""
for _cmake_cand in \
  ${RAW2DD_QT_PREFIX:+"${RAW2DD_QT_PREFIX}/lib/cmake"} \
  ${RAW2DD_QT_PREFIX:+"${RAW2DD_QT_PREFIX}"} \
  "/usr/lib/${MULTIARCH_TRIPLET}/cmake" \
  "/usr/lib64/cmake" \
  "/usr/lib/cmake"; do
  if [ -n "${_cmake_cand}" ] && [ -f "${_cmake_cand}/Qt6Widgets/Qt6WidgetsConfig.cmake" ]; then
    QT_CMAKE_PREFIX="${_cmake_cand}"
    break
  fi
done
if [ -z "${QT_CMAKE_PREFIX}" ]; then
  MISSING_ITEMS+=("Qt6 CMake package: qt6-base-dev (Qt6WidgetsConfig.cmake)")
fi

MOC_FOUND=0
for _moc_cand in \
  ${RAW2DD_QT_PREFIX:+"${RAW2DD_QT_PREFIX}/libexec/moc"} \
  ${RAW2DD_QT_PREFIX:+"${RAW2DD_QT_PREFIX}/lib/qt6/libexec/moc"} \
  "/usr/lib/qt6/libexec/moc" \
  "/usr/lib/${MULTIARCH_TRIPLET}/qt6/libexec/moc" \
  "/usr/lib64/qt6/libexec/moc"; do
  if [ -n "${_moc_cand}" ] && [ -x "${_moc_cand}" ]; then
    MOC_FOUND=1
    break
  fi
done
if [ "${MOC_FOUND}" -eq 0 ] && command -v moc >/dev/null 2>&1; then
  MOC_FOUND=1
fi
if [ "${MOC_FOUND}" -eq 0 ]; then
  MISSING_ITEMS+=("Qt6 moc tool: qt6-base-dev-tools")
fi

QT_PLUGIN_ROOT=""
for _plug_cand in \
  ${RAW2DD_QT_PREFIX:+"${RAW2DD_QT_PREFIX}/lib/qt6/plugins"} \
  ${RAW2DD_QT_PREFIX:+"${RAW2DD_QT_PREFIX}/plugins"} \
  "/usr/lib/${MULTIARCH_TRIPLET}/qt6/plugins" \
  "/usr/lib64/qt6/plugins" \
  "/usr/lib/qt6/plugins"; do
  if [ -n "${_plug_cand}" ] && [ -d "${_plug_cand}/platforms" ]; then
    QT_PLUGIN_ROOT="${_plug_cand}"
    break
  fi
done
if [ -z "${QT_PLUGIN_ROOT}" ] && command -v qtpaths6 >/dev/null 2>&1; then
  _qtp_dir="$(qtpaths6 --plugin-dir 2>/dev/null | head -n 1 || true)"
  if [ -n "${_qtp_dir}" ] && [ -d "${_qtp_dir}/platforms" ]; then
    QT_PLUGIN_ROOT="${_qtp_dir}"
  fi
fi

if [ -z "${QT_PLUGIN_ROOT}" ] || [ ! -f "${QT_PLUGIN_ROOT}/platforms/libqxcb.so" ]; then
  MISSING_ITEMS+=("Qt6 X11 platform plugin: qt6-base-dev (platforms/libqxcb.so)")
fi
if [ -z "${QT_PLUGIN_ROOT}" ] || [ ! -f "${QT_PLUGIN_ROOT}/platforms/libqwayland-generic.so" ]; then
  MISSING_ITEMS+=("Qt6 Wayland platform plugin: qt6-wayland (platforms/libqwayland-generic.so)")
fi

XCB_CURSOR_FOUND=0
for _xcb_cand in \
  ${RAW2DD_QT_PREFIX:+"${RAW2DD_QT_PREFIX}/lib/libxcb-cursor.so.0"} \
  "/usr/lib/${MULTIARCH_TRIPLET}/libxcb-cursor.so.0" \
  "/lib/${MULTIARCH_TRIPLET}/libxcb-cursor.so.0" \
  "/usr/lib64/libxcb-cursor.so.0" \
  "/usr/lib/libxcb-cursor.so.0"; do
  if [ -n "${_xcb_cand}" ] && [ -e "${_xcb_cand}" ]; then
    XCB_CURSOR_FOUND=1
    break
  fi
done
if [ "${XCB_CURSOR_FOUND}" -eq 0 ] && command -v ldconfig >/dev/null 2>&1; then
  if (LC_ALL=C ldconfig -p 2>/dev/null || true) | grep -Fq "libxcb-cursor.so.0"; then
    XCB_CURSOR_FOUND=1
  fi
fi
if [ "${XCB_CURSOR_FOUND}" -eq 0 ]; then
  MISSING_ITEMS+=("XCB cursor runtime library: libxcb-cursor0 (libxcb-cursor.so.0)")
fi

if [ ! -f "/usr/include/zlib.h" ] && [ ! -f "/usr/include/${MULTIARCH_TRIPLET}/zlib.h" ] && [ -z "${RAW2DD_ZLIB_INCLUDE:-}" ]; then
  MISSING_ITEMS+=("zlib development header: zlib1g-dev (/usr/include/zlib.h)")
fi

if [ "${#MISSING_ITEMS[@]}" -gt 0 ]; then
  echo "[ERROR] Missing required host build dependencies:" >&2
  for _m in "${MISSING_ITEMS[@]}"; do
    echo "  - ${_m}" >&2
  done
  echo "" >&2
  echo "Install dependencies on Ubuntu 24.04 / Debian with:" >&2
  echo "  ${APT_INSTALL_HINT}" >&2
  exit 1
fi

create_exec_capable_tmp_dir_linux() {
  local cand_base real_base tmp_d probe_bin
  for cand_base in ${RAW2DD_TMP_BASE:+"${RAW2DD_TMP_BASE}"} "/tmp" "/var/tmp"; do
    [ -n "${cand_base}" ] && [ -d "${cand_base}" ] && [ -w "${cand_base}" ] || continue
    real_base="$(cd "${cand_base}" && pwd -P)"
    tmp_d="$(mktemp -d "${real_base}/raw2dd_linux_build.XXXXXXXX" 2>/dev/null || true)"
    [ -n "${tmp_d}" ] && [ -d "${tmp_d}" ] || continue
    probe_bin="${tmp_d}/.exec_probe"
    if [ -x "/bin/true" ]; then
      cp -L "/bin/true" "${probe_bin}" 2>/dev/null || true
    elif [ -x "/usr/bin/true" ]; then
      cp -L "/usr/bin/true" "${probe_bin}" 2>/dev/null || true
    fi
    if [ -f "${probe_bin}" ]; then
      chmod 755 "${probe_bin}" 2>/dev/null || true
      if ! "${probe_bin}" >/dev/null 2>&1; then
        rm -rf "${tmp_d}" 2>/dev/null || true
        continue
      fi
      rm -f "${probe_bin}" 2>/dev/null || true
    fi
    printf '%s\n' "${tmp_d}"
    return 0
  done
  return 1
}

WORK_TMP_DIR="$(create_exec_capable_tmp_dir_linux || true)"
if [ -z "${WORK_TMP_DIR}" ] || [ ! -d "${WORK_TMP_DIR}" ]; then
  echo "[ERROR] Failed to create an executable temporary build workspace under /tmp or /var/tmp." >&2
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
TMP_OUT_ZIP="${WORK_TMP_DIR}/${PKG_NAME}.zip"

echo "[1/4] Staging source into temporary workspace and compiling C++20 / Qt6 Release target..."
mkdir -p "${SRC_WORK_DIR}"
cp -L "${PROJECT_DIR}/CMakeLists.txt" "${SRC_WORK_DIR}/CMakeLists.txt"
cp -RL "${PROJECT_DIR}/include" "${SRC_WORK_DIR}/include"
cp -RL "${PROJECT_DIR}/src" "${SRC_WORK_DIR}/src"

CMAKE_EXTRA_ARGS=(
  -DCMAKE_PREFIX_PATH="${QT_CMAKE_PREFIX};/usr"
  -DCMAKE_EXE_LINKER_FLAGS="-Wl,-s"
)
if [ "${RAW2DD_PRESERVE_PATH:-0}" != "1" ]; then
  CMAKE_EXTRA_ARGS+=(-DCMAKE_IGNORE_PREFIX_PATH="/usr/local")
  if [ -x "/usr/bin/g++" ]; then
    CMAKE_EXTRA_ARGS+=(-DCMAKE_CXX_COMPILER=/usr/bin/g++)
  fi
fi
case "${WORK_TMP_DIR}" in
  *[[:space:]=]*) ;;
  *)
    CMAKE_EXTRA_ARGS+=(-DCMAKE_CXX_FLAGS="-ffile-prefix-map=${WORK_TMP_DIR}=.")
    ;;
esac

NCPU="$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo "4")"
cmake -S "${SRC_WORK_DIR}" -B "${BUILD_DIR}" -G "${GENERATOR}" \
  -DCMAKE_BUILD_TYPE=Release \
  "${CMAKE_EXTRA_ARGS[@]}"
cmake --build "${BUILD_DIR}" -j"${NCPU}"

if [ ! -f "${BUILD_DIR}/Raw2DDManager" ]; then
  echo "[ERROR] Compiled executable was not produced: ${BUILD_DIR}/Raw2DDManager" >&2
  exit 1
fi

echo ""
echo "[2/4] Bundling minimal whitelisted Qt6 plugins and shared libraries..."
mkdir -p "${STAGE_PKG_DIR}/lib" "${STAGE_PKG_DIR}/plugins"
cp -L "${BUILD_DIR}/Raw2DDManager" "${STAGE_PKG_DIR}/Raw2DDManager"
chmod 755 "${STAGE_PKG_DIR}/Raw2DDManager"
if command -v strip >/dev/null 2>&1; then
  strip --strip-unneeded "${STAGE_PKG_DIR}/Raw2DDManager"
fi

# Strict explicit plugin whitelist: never wildcard-copy third-party / theme / KDE / GTK plugins installed on host
copy_whitelisted_qt_plugin() {
  local rel_sub="$1" so_name="$2"
  if [ -f "${QT_PLUGIN_ROOT}/${rel_sub}/${so_name}" ]; then
    mkdir -p "${STAGE_PKG_DIR}/plugins/${rel_sub}"
    cp -L "${QT_PLUGIN_ROOT}/${rel_sub}/${so_name}" "${STAGE_PKG_DIR}/plugins/${rel_sub}/${so_name}"
  fi
}

for plat_so in libqxcb.so libqwayland-generic.so libqwayland-egl.so; do
  copy_whitelisted_qt_plugin "platforms" "${plat_so}"
done
for ime_so in libibusplatforminputcontextplugin.so libcomposeplatforminputcontextplugin.so; do
  copy_whitelisted_qt_plugin "platforminputcontexts" "${ime_so}"
done
for xcb_gl_so in libqxcb-egl-integration.so libqxcb-glx-integration.so; do
  copy_whitelisted_qt_plugin "xcbglintegrations" "${xcb_gl_so}"
done
for wl_shell_so in libxdg-shell.so libwl-shell-plugin.so libivi-shell.so libqt-shell.so libfullscreen-shell-v1.so; do
  copy_whitelisted_qt_plugin "wayland-shell-integration" "${wl_shell_so}"
done
for wl_dec_so in libbradient.so; do
  copy_whitelisted_qt_plugin "wayland-decoration-client" "${wl_dec_so}"
done
for wl_gfx_so in libqt-plugin-wayland-egl.so libshm-emulation-server.so libvulkan-server.so libdrm-egl-server.so libdmabuf-server.so; do
  copy_whitelisted_qt_plugin "wayland-graphics-integration-client" "${wl_gfx_so}"
done

if [ ! -f "${STAGE_PKG_DIR}/plugins/platforms/libqxcb.so" ]; then
  echo "[ERROR] Required platform plugin plugins/platforms/libqxcb.so is missing." >&2
  exit 1
fi
if [ ! -f "${STAGE_PKG_DIR}/plugins/platforms/libqwayland-generic.so" ]; then
  echo "[ERROR] Required platform plugin plugins/platforms/libqwayland-generic.so is missing." >&2
  exit 1
fi

run_collect_ldd_linux() {
  if [ -n "${RAW2DD_QT_PREFIX:-}" ] && [ -d "${RAW2DD_QT_PREFIX}/lib" ]; then
    env "LD_LIBRARY_PATH=${RAW2DD_QT_PREFIX}/lib" LC_ALL=C ldd "$1"
  else
    env LC_ALL=C ldd "$1"
  fi
}

# Secondary guard: prune any optional sub-plugin that references forbidden Qt/KDE modules or has missing optional host drivers
while IFS= read -r -d "" cand_plug; do
  case "$(basename "$cand_plug")" in
    libqxcb.so|libqwayland-generic.so)
      continue
      ;;
  esac
  cand_ldd_out="$(run_collect_ldd_linux "$cand_plug" 2>/dev/null || true)"
  if (LC_ALL=C readelf -d "$cand_plug" 2>/dev/null || true) | grep -Eq "\(NEEDED\).*(libQt6(Network|Qml|Quick|VirtualKeyboard|Pdf|WebEngine|ShaderTools|Quick3D|Positioning|Sensors|Multimedia|WebChannel|WebSockets)|libKF[56]|libLayerShell)" \
     || grep -Eq "(libQt6(Network|Qml|Quick|VirtualKeyboard|Pdf|WebEngine|ShaderTools|Quick3D|Positioning|Sensors|Multimedia|WebChannel|WebSockets)|libKF[56]|libLayerShell)" <<< "${cand_ldd_out}" \
     || grep -Fq "not found" <<< "${cand_ldd_out}"; then
    rm -f "$cand_plug"
  fi
done < <(find "${STAGE_PKG_DIR}/plugins" -name "*.so" -type f -print0)
find "${STAGE_PKG_DIR}/plugins" -mindepth 1 -type d -empty -delete 2>/dev/null || true

is_excluded_system_or_driver_so() {
  case "$1" in
    libc.so*|libm.so*|libdl.so*|librt.so*|libpthread.so*|libresolv.so*|libutil.so*|ld-linux*|linux-vdso*|\
    libstdc++.so*|libgcc_s.so*|libz.so*|\
    libGL*.so*|libEGL*.so*|libGLES*.so*|libOpenGL.so*|libglapi.so*|libgbm.so*|libdrm*.so*|libvulkan*.so*|\
    libwayland-client.so*|libwayland-cursor.so*|libwayland-egl.so*|libwayland-server.so*|\
    libX11.so*|libX11-xcb.so*|libXext.so*|libXrender.so*|libXcursor.so*|libXfixes.so*|libXi.so*|libXrandr.so*|libXau.so*|libXdmcp.so*|libxcb.so*|\
    libfontconfig.so*|libfreetype.so*|libexpat.so*|libdbus-1.so*|libsystemd.so*|libudev.so*)
      return 0
      ;;
  esac
  return 1
}

TAB_CH="$(printf '\t')"
collect_deps() {
  local target="$1" req_name lib req_base base dst_name
  while IFS="$TAB_CH" read -r req_name lib; do
    [ -n "$lib" ] && [ -e "$lib" ] || continue
    req_base="$(basename "$req_name")"
    base="$(basename "$lib")"
    if is_excluded_system_or_driver_so "$req_base" || is_excluded_system_or_driver_so "$base"; then
      continue
    fi
    dst_name="${req_base:-$base}"
    if [ ! -e "${STAGE_PKG_DIR}/lib/$dst_name" ]; then
      cp -L "$lib" "${STAGE_PKG_DIR}/lib/$dst_name"
      chmod 644 "${STAGE_PKG_DIR}/lib/$dst_name"
    fi
  done < <( (run_collect_ldd_linux "$target" 2>/dev/null || true) | awk '
    /=> \// {
      req = $1
      line = $0
      sub(/^[^=]*=>[[:space:]]+/, "", line)
      sub(/[[:space:]]+\(0x[0-9a-fA-F]+\)[[:space:]]*$/, "", line)
      if (length(req) > 0 && length(line) > 0) {
        printf "%s\t%s\n", req, line
      }
    }
  ' )
}
collect_deps "${STAGE_PKG_DIR}/Raw2DDManager"
while IFS= read -r -d "" pso; do collect_deps "$pso"; done < <(find "${STAGE_PKG_DIR}/plugins" -name "*.so" -type f -print0)
for _pass in 1 2 3 4; do
  before_cnt="$(find "${STAGE_PKG_DIR}/lib" -maxdepth 1 -type f | wc -l)"
  while IFS= read -r -d "" lso; do collect_deps "$lso"; done < <(find "${STAGE_PKG_DIR}/lib" -maxdepth 1 -type f -name "*.so*" -print0)
  [ "$before_cnt" -eq "$(find "${STAGE_PKG_DIR}/lib" -maxdepth 1 -type f | wc -l)" ] && break
done

# Compute readelf -d (DT_NEEDED) BFS reachable set from Raw2DDManager and whitelisted plugins; prune any unreachable .so
declare -A REACHABLE_SO=()
declare -A SONAME_TO_FILE=()
while IFS= read -r -d "" lso; do
  lbase="$(basename "$lso")"
  SONAME_TO_FILE["$lbase"]="$lso"
  lsoname="$( (LC_ALL=C readelf -d "$lso" 2>/dev/null || true) | sed -n 's/.*(SONAME)[^[]*\[\([^]]*\)\].*/\1/p' | awk 'NR==1 {print}' )"
  [ -n "$lsoname" ] && SONAME_TO_FILE["$lsoname"]="$lso"
done < <(find "${STAGE_PKG_DIR}/lib" -maxdepth 1 -type f -name "*.so*" -print0)

BFS_QUEUE=("${STAGE_PKG_DIR}/Raw2DDManager")
while IFS= read -r -d "" pso; do BFS_QUEUE+=("$pso"); done < <(find "${STAGE_PKG_DIR}/plugins" -name "*.so" -type f -print0)

declare -A VISITED_ELF=()
q_idx=0
while [ "$q_idx" -lt "${#BFS_QUEUE[@]}" ]; do
  cur_elf="${BFS_QUEUE[$q_idx]}"
  q_idx=$((q_idx + 1))
  [ -n "${VISITED_ELF[$cur_elf]:-}" ] && continue
  VISITED_ELF["$cur_elf"]=1
  while IFS= read -r needed_name; do
    [ -n "$needed_name" ] || continue
    if [ -n "${SONAME_TO_FILE[$needed_name]:-}" ]; then
      matched_file="${SONAME_TO_FILE[$needed_name]}"
      matched_base="$(basename "$matched_file")"
      if [ -z "${REACHABLE_SO[$matched_base]:-}" ]; then
        REACHABLE_SO["$matched_base"]=1
        BFS_QUEUE+=("$matched_file")
      fi
    fi
  done < <( (LC_ALL=C readelf -d "$cur_elf" 2>/dev/null || true) | sed -n 's/.*(NEEDED)[^[]*\[\([^]]*\)\].*/\1/p' )
done

while IFS= read -r -d "" lso; do
  lbase="$(basename "$lso")"
  [ -z "${REACHABLE_SO[$lbase]:-}" ] && rm -f "$lso"
done < <(find "${STAGE_PKG_DIR}/lib" -maxdepth 1 -type f -name "*.so*" -print0)

for forbidden_glob in "libQt6VirtualKeyboard*" "libQt6Qml*" "libQt6Quick*" "libQt6Network*" "libQt6Pdf*" "libQt6WebEngine*"; do
  if compgen -G "${STAGE_PKG_DIR}/lib/${forbidden_glob}" >/dev/null || [ -n "$(find "${STAGE_PKG_DIR}/plugins" -name "${forbidden_glob}" -print -quit 2>/dev/null)" ]; then
    echo "[ERROR] Forbidden or GPL-only Qt module detected in bundle: ${forbidden_glob}" >&2
    exit 1
  fi
done

# Keep bundled LGPL .so files completely unmodified; verify standard linker DT_RPATH ($ORIGIN/lib) on Raw2DDManager binary
chmod -R u+w "${STAGE_PKG_DIR}"
find "${STAGE_PKG_DIR}" -type d -exec chmod 755 {} +
find "${STAGE_PKG_DIR}/lib" "${STAGE_PKG_DIR}/plugins" -type f -exec chmod 644 {} +
chmod 755 "${STAGE_PKG_DIR}/Raw2DDManager"

MAIN_DYN_TAGS="$(LC_ALL=C readelf -d "${STAGE_PKG_DIR}/Raw2DDManager" 2>/dev/null || true)"
if ! grep -F "(RPATH)" <<< "$MAIN_DYN_TAGS" | grep -Fq '[$ORIGIN/lib]' || grep -Fq "(RUNPATH)" <<< "$MAIN_DYN_TAGS"; then
  echo "[ERROR] Raw2DDManager is missing standard linker DT_RPATH (\$ORIGIN/lib)." >&2
  exit 1
fi

cat > "${STAGE_PKG_DIR}/qt.conf" << "QTCONF"
[Paths]
Prefix = .
Plugins = plugins
QTCONF
chmod 644 "${STAGE_PKG_DIR}/qt.conf"

cat > "${STAGE_PKG_DIR}/run_raw2dd_manager.sh" << "LAUNCHER"
#!/usr/bin/env bash
set -euo pipefail
unset CDPATH
SCRIPT_PATH="$(readlink -f "${BASH_SOURCE[0]}" 2>/dev/null || printf "%s\n" "${BASH_SOURCE[0]}")"
APP_DIR="$(cd "$(dirname "$SCRIPT_PATH")" && pwd -P)"
unset QT_QPA_PLATFORM_PLUGIN_PATH
export RAW2DD_BUNDLED_PLUGIN_DIR="$APP_DIR/plugins"
export RAW2DD_BUNDLED_LIB_DIR="$APP_DIR/lib"
export QT_PLUGIN_PATH="$APP_DIR/plugins"
export LD_LIBRARY_PATH="$APP_DIR/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export QT_LOGGING_RULES="qt.qpa.theme*=false"
export QT_DISABLE_SHADER_DISK_CACHE="1"

# Launch GUI as unprivileged user (preserves Wayland/X11 drag-and-drop; privileged I/O worker elevates internally)
exec "$APP_DIR/Raw2DDManager" "$@"
LAUNCHER
chmod 755 "${STAGE_PKG_DIR}/run_raw2dd_manager.sh"

cp -L "${PROJECT_DIR}/LICENSE" "${STAGE_PKG_DIR}/LICENSE"
cp -L "${PROJECT_DIR}/README.md" "${STAGE_PKG_DIR}/README.md"
cp -L "${PROJECT_DIR}/MANUAL.md" "${STAGE_PKG_DIR}/MANUAL.md"
rm -rf "${STAGE_PKG_DIR}/licenses"
mkdir -p "${STAGE_PKG_DIR}/licenses"
for _lic_file in LICENSE.LGPLv3.txt LICENSE.GPLv3.txt THIRD_PARTY_LICENSES.txt; do
  cp -L "${PROJECT_DIR}/licenses/${_lic_file}" "${STAGE_PKG_DIR}/licenses/${_lic_file}"
  chmod 644 "${STAGE_PKG_DIR}/licenses/${_lic_file}"
done
chmod 755 "${STAGE_PKG_DIR}/licenses"
chmod 644 "${STAGE_PKG_DIR}/LICENSE" "${STAGE_PKG_DIR}/README.md" "${STAGE_PKG_DIR}/MANUAL.md"

for req_doc in \
  "${STAGE_PKG_DIR}/LICENSE" \
  "${STAGE_PKG_DIR}/README.md" \
  "${STAGE_PKG_DIR}/MANUAL.md" \
  "${STAGE_PKG_DIR}/licenses/LICENSE.LGPLv3.txt" \
  "${STAGE_PKG_DIR}/licenses/LICENSE.GPLv3.txt" \
  "${STAGE_PKG_DIR}/licenses/THIRD_PARTY_LICENSES.txt"; do
  if [ ! -f "$req_doc" ] || [ -L "$req_doc" ]; then
    echo "[ERROR] Failed to bundle required document: $req_doc" >&2
    exit 1
  fi
done

FOUND_SYMLINKS="$(find "${STAGE_PKG_DIR}" -type l -print 2>/dev/null || true)"
if [ -n "${FOUND_SYMLINKS}" ]; then
  echo "[ERROR] Unexpected symbolic links detected in Linux release package:" >&2
  printf '%s\n' "${FOUND_SYMLINKS}" >&2
  exit 1
fi

echo ""
echo "[3/4] Verifying shared library resolution (unmodified .so + main binary DT_RPATH)..."
STAGE_ABS="$(cd "${STAGE_PKG_DIR}" && pwd -P)"
MISSING=""
MAIN_LDD_OUT="$(env -u LD_LIBRARY_PATH LC_ALL=C ldd "${STAGE_PKG_DIR}/Raw2DDManager" 2>/dev/null || true)"
MAIN_NOT_FOUND="$(grep "not found" <<< "$MAIN_LDD_OUT" || true)"
if [ -n "$MAIN_NOT_FOUND" ]; then
  MISSING="${MISSING}Raw2DDManager (DT_RPATH): ${MAIN_NOT_FOUND}"$'\n'
fi
for core_qt in libQt6Core.so.6 libQt6Gui.so.6 libQt6Widgets.so.6; do
  if ! grep -Fq "${STAGE_ABS}/lib/${core_qt}" <<< "$MAIN_LDD_OUT"; then
    MISSING="${MISSING}Raw2DDManager (DT_RPATH not bound to bundled lib): ${core_qt}"$'\n'
  fi
done
while IFS= read -r -d "" target; do
  while IFS= read -r needed_name; do
    [ -n "$needed_name" ] || continue
    if is_excluded_system_or_driver_so "$needed_name"; then
      continue
    fi
    if [ -z "${SONAME_TO_FILE[$needed_name]:-}" ] || [ ! -f "${SONAME_TO_FILE[$needed_name]}" ] || [ ! -f "${STAGE_PKG_DIR}/lib/${needed_name}" ]; then
      MISSING="${MISSING}$(basename "$target") -> unbundled NEEDED: ${needed_name}"$'\n'
    fi
  done < <( (LC_ALL=C readelf -d "$target" 2>/dev/null || true) | sed -n 's/.*(NEEDED)[^[]*\[\([^]]*\)\].*/\1/p' )
  out="$(env "LD_LIBRARY_PATH=${STAGE_ABS}/lib" LC_ALL=C ldd "$target" 2>/dev/null | grep "not found" || true)"
  if [ -n "$out" ]; then
    MISSING="${MISSING}$(basename "$target"): ${out}"$'\n'
  fi
done < <(find "${STAGE_PKG_DIR}/Raw2DDManager" "${STAGE_PKG_DIR}/lib" "${STAGE_PKG_DIR}/plugins" -type f \( -name "Raw2DDManager" -o -name "*.so" -o -name "*.so.*" \) -print0 2>/dev/null)

if [ -n "$MISSING" ]; then
  echo "[ERROR] Unresolved shared library dependencies detected:" >&2
  printf "%s" "$MISSING" >&2
  exit 1
fi

LIB_CNT="$(find "${STAGE_PKG_DIR}/lib" -maxdepth 1 -type f | wc -l | tr -d ' ')"

echo ""
echo "[4/4] Creating release ZIP archive, verifying decompressed streams, and cleaning temporary files..."
python3 - "${STAGE_ROOT}" "${PKG_NAME}" "${TMP_OUT_ZIP}" << 'PYZIP'
import hashlib, os, stat, sys, time, zipfile

stage_root, pkg_name, out_zip = sys.argv[1], sys.argv[2], sys.argv[3]
pkg_dir = os.path.join(stage_root, pkg_name)
expected_hashes = {}

with zipfile.ZipFile(out_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
    for root, dirs, files in os.walk(pkg_dir):
        dirs.sort()
        files.sort()
        rel_dir = os.path.relpath(root, stage_root).replace(os.sep, "/")
        st_d = os.lstat(root)
        dt_d = time.localtime(st_d.st_mtime)[:6]
        if dt_d[0] < 1980:
            dt_d = (2026, 1, 1, 0, 0, 0)
        zi_d = zipfile.ZipInfo(rel_dir.rstrip("/") + "/", date_time=dt_d)
        zi_d.create_system = 3
        zi_d.external_attr = ((stat.S_IFDIR | 0o755) << 16) | 0x10
        zf.writestr(zi_d, b"")
        for fn in files:
            full_p = os.path.join(root, fn)
            rel_p = os.path.relpath(full_p, stage_root).replace(os.sep, "/")
            st_f = os.lstat(full_p)
            if stat.S_ISLNK(st_f.st_mode):
                raise RuntimeError("Unexpected symlink in Linux package: " + rel_p)
            dt_f = time.localtime(st_f.st_mtime)[:6]
            if dt_f[0] < 1980:
                dt_f = (2026, 1, 1, 0, 0, 0)
            mode = 0o755 if (st_f.st_mode & 0o111) else 0o644
            zi_f = zipfile.ZipInfo(rel_p, date_time=dt_f)
            zi_f.compress_type = zipfile.ZIP_DEFLATED
            zi_f.create_system = 3
            zi_f.external_attr = ((stat.S_IFREG | mode) << 16)
            with open(full_p, "rb") as fp:
                raw_bytes = fp.read()
            expected_hashes[rel_p] = hashlib.sha256(raw_bytes).hexdigest()
            zf.writestr(zi_f, raw_bytes)

with zipfile.ZipFile(out_zip, "r") as zf:
    bad_crc = zf.testzip()
    if bad_crc is not None:
        raise RuntimeError("Corrupt ZIP entry CRC: " + bad_crc)
    names = set(zf.namelist())
    file_entries = [n for n in zf.namelist() if not n.endswith("/")]
    if len(file_entries) != len(expected_hashes):
        raise RuntimeError(f"ZIP file entry count mismatch: {len(file_entries)} vs {len(expected_hashes)}")
    for req_exec in (f"{pkg_name}/Raw2DDManager", f"{pkg_name}/run_raw2dd_manager.sh"):
        if req_exec not in names:
            raise RuntimeError("Missing executable in ZIP: " + req_exec)
        mode = (zf.getinfo(req_exec).external_attr >> 16) & 0o777
        if (mode & 0o111) != 0o111:
            raise RuntimeError(f"Executable bit missing on {req_exec}: {oct(mode)}")
    for req_f in (
        f"{pkg_name}/plugins/platforms/libqxcb.so",
        f"{pkg_name}/plugins/platforms/libqwayland-generic.so",
        f"{pkg_name}/qt.conf",
        f"{pkg_name}/LICENSE",
        f"{pkg_name}/README.md",
        f"{pkg_name}/MANUAL.md",
        f"{pkg_name}/licenses/LICENSE.LGPLv3.txt",
        f"{pkg_name}/licenses/LICENSE.GPLv3.txt",
        f"{pkg_name}/licenses/THIRD_PARTY_LICENSES.txt",
    ):
        if req_f not in names or zf.getinfo(req_f).file_size <= 0:
            raise RuntimeError("Missing or empty required entry in ZIP: " + req_f)
    for ent_name in file_entries:
        if ent_name not in expected_hashes:
            raise RuntimeError("Unexpected ZIP entry: " + ent_name)
        actual_sha = hashlib.sha256(zf.read(ent_name)).hexdigest()
        if actual_sha != expected_hashes[ent_name]:
            raise RuntimeError("Corrupt ZIP stream or SHA-256 mismatch: " + ent_name)
PYZIP

if [ ! -f "${TMP_OUT_ZIP}" ] || [ ! -s "${TMP_OUT_ZIP}" ]; then
  echo "[ERROR] Failed to generate release ZIP archive: ${TMP_OUT_ZIP}" >&2
  exit 1
fi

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

echo "============================================================"
echo " [OK] Linux (${LINUX_ARCH}) Release Build Completed"
echo " Bundled shared libraries: ${LIB_CNT}"
echo " Temporary build files   : deleted"
echo " Output ZIP              : ${DIST_ZIP}"
echo "============================================================"
