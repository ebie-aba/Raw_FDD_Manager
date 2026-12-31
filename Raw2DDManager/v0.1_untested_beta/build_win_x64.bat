@echo off
setlocal EnableExtensions DisableDelayedExpansion

echo ============================================================
echo  RAW 2DD FDD Block Manager - Windows x64 Release Build (Untested Beta)
echo  Toolchain Source URL : https://www.msys2.org/
echo  UCRT64 Package Repo  : https://repo.msys2.org/mingw/ucrt64/
echo ============================================================
echo.

set "_HAS_ORIG_TEMP=0"
if defined TEMP set "_HAS_ORIG_TEMP=1"
set "_ORIG_TEMP=%TEMP%"
set "_HAS_ORIG_TMP=0"
if defined TMP set "_HAS_ORIG_TMP=1"
set "_ORIG_TMP=%TMP%"

set "_DIST_ZIP_ACTIVE=0"
set "WORK_TMP_DIR="

set "PROJECT_DIR=%~dp0"
if "%PROJECT_DIR:~-1%"=="\" set "PROJECT_DIR=%PROJECT_DIR:~0,-1%"

set "_WIN_ROOT=%SystemRoot%"
if not defined _WIN_ROOT set "_WIN_ROOT=C:\Windows"
set "_WIN_ROOT=%_WIN_ROOT:"=%"
if not defined _WIN_ROOT set "_WIN_ROOT=C:\Windows"
:trim_win_root
if not "%_WIN_ROOT:~-1%"=="\" goto :trim_win_root_done
set "_WIN_ROOT=%_WIN_ROOT:~0,-1%"
goto :trim_win_root
:trim_win_root_done

if not defined MSYS2_UCRT64 set "MSYS2_UCRT64=C:\msys64\ucrt64"
set "MSYS2_UCRT64=%MSYS2_UCRT64:"=%"
if not defined MSYS2_UCRT64 set "MSYS2_UCRT64=C:\msys64\ucrt64"
set "MSYS2_UCRT64=%MSYS2_UCRT64:/=\%"
:trim_msys2_slash
if not "%MSYS2_UCRT64:~-1%"=="\" goto :trim_msys2_done
set "MSYS2_UCRT64=%MSYS2_UCRT64:~0,-1%"
goto :trim_msys2_slash
:trim_msys2_done

set "PKG_NAME=Raw2DDManager_v0.1_Win_x64_untested_beta"
set "DIST_ROOT=%PROJECT_DIR%\dist"
set "LEGACY_BUILD_DIR=%PROJECT_DIR%\build_win"
set "LEGACY_UNPACKED_DIR=%DIST_ROOT%\%PKG_NAME%"
set "DIST_ZIP=%DIST_ROOT%\%PKG_NAME%.zip"

set "_DEP_MISSING=0"
if not exist "%MSYS2_UCRT64%\bin\gcc.exe" set "_DEP_MISSING=1"
if not exist "%MSYS2_UCRT64%\bin\g++.exe" set "_DEP_MISSING=1"
if not exist "%MSYS2_UCRT64%\bin\windres.exe" set "_DEP_MISSING=1"
if not exist "%MSYS2_UCRT64%\bin\objdump.exe" set "_DEP_MISSING=1"
if not exist "%MSYS2_UCRT64%\bin\cmake.exe" set "_DEP_MISSING=1"
if not exist "%MSYS2_UCRT64%\bin\ninja.exe" set "_DEP_MISSING=1"
if not exist "%MSYS2_UCRT64%\lib\cmake\Qt6Widgets\Qt6WidgetsConfig.cmake" set "_DEP_MISSING=1"
if not exist "%MSYS2_UCRT64%\bin\Qt6Core.dll" set "_DEP_MISSING=1"
if not exist "%MSYS2_UCRT64%\bin\Qt6Gui.dll" set "_DEP_MISSING=1"
if not exist "%MSYS2_UCRT64%\bin\Qt6Widgets.dll" set "_DEP_MISSING=1"
if not exist "%MSYS2_UCRT64%\include\zlib.h" set "_DEP_MISSING=1"
if not exist "%MSYS2_UCRT64%\bin\zlib1.dll" set "_DEP_MISSING=1"

set "_QWIN_FOUND=0"
if exist "%MSYS2_UCRT64%\share\qt6\plugins\platforms\qwindows.dll" set "_QWIN_FOUND=1"
if exist "%MSYS2_UCRT64%\lib\qt6\plugins\platforms\qwindows.dll" set "_QWIN_FOUND=1"
if exist "%MSYS2_UCRT64%\plugins\platforms\qwindows.dll" set "_QWIN_FOUND=1"
if exist "%MSYS2_UCRT64%\bin\qtpaths6.exe" set "_QWIN_FOUND=1"
if exist "%MSYS2_UCRT64%\bin\qtpaths.exe" set "_QWIN_FOUND=1"
if not "%_QWIN_FOUND%"=="1" set "_DEP_MISSING=1"

if not "%_DEP_MISSING%"=="1" goto :msys_deps_ok
echo [ERROR] Required MSYS2 UCRT64 toolchain or library packages ^(gcc / cmake / ninja / qt6-base / zlib^) were not found under: "%MSYS2_UCRT64%"
echo Install MSYS2 ^( https://www.msys2.org/ ^), open the MSYS2 UCRT64 terminal, and run:
echo   pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-qt6-base mingw-w64-ucrt-x86_64-zlib
goto :fail_exit

:msys_deps_ok
set "_PS_EXE="
if exist "%_WIN_ROOT%\System32\WindowsPowerShell\v1.0\powershell.exe" set "_PS_EXE=%_WIN_ROOT%\System32\WindowsPowerShell\v1.0\powershell.exe"
if exist "%_WIN_ROOT%\Sysnative\WindowsPowerShell\v1.0\powershell.exe" set "_PS_EXE=%_WIN_ROOT%\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
if defined _PS_EXE goto :ps_exe_ok
echo [ERROR] Windows PowerShell ^(powershell.exe^) was not found under: "%_WIN_ROOT%"
goto :fail_exit

:ps_exe_ok
set "_XCOPY_EXE="
if exist "%_WIN_ROOT%\System32\xcopy.exe" set "_XCOPY_EXE=%_WIN_ROOT%\System32\xcopy.exe"
if exist "%_WIN_ROOT%\Sysnative\xcopy.exe" set "_XCOPY_EXE=%_WIN_ROOT%\Sysnative\xcopy.exe"
if defined _XCOPY_EXE goto :xcopy_exe_ok
echo [ERROR] Windows xcopy.exe was not found under: "%_WIN_ROOT%"
goto :fail_exit

:xcopy_exe_ok
set "_PROJ_MISSING=0"
if not exist "%PROJECT_DIR%\CMakeLists.txt" set "_PROJ_MISSING=1"
if not exist "%PROJECT_DIR%\src\main.cpp" set "_PROJ_MISSING=1"
if not exist "%PROJECT_DIR%\win\app.rc" set "_PROJ_MISSING=1"
if not exist "%PROJECT_DIR%\win\app.manifest" set "_PROJ_MISSING=1"
if not exist "%PROJECT_DIR%\win\deploy_deps.ps1" set "_PROJ_MISSING=1"
if not exist "%PROJECT_DIR%\LICENSE" set "_PROJ_MISSING=1"
if not exist "%PROJECT_DIR%\README.md" set "_PROJ_MISSING=1"
if not exist "%PROJECT_DIR%\MANUAL.md" set "_PROJ_MISSING=1"
if not exist "%PROJECT_DIR%\licenses\LICENSE.LGPLv3.txt" set "_PROJ_MISSING=1"
if not exist "%PROJECT_DIR%\licenses\LICENSE.GPLv3.txt" set "_PROJ_MISSING=1"
if not exist "%PROJECT_DIR%\licenses\THIRD_PARTY_LICENSES.txt" set "_PROJ_MISSING=1"
if not "%_PROJ_MISSING%"=="1" goto :proj_files_ok
echo [ERROR] Required project source or license files are missing under: "%PROJECT_DIR%"
goto :fail_exit

:proj_files_ok
set "_WIN_SYS_PATH=%_WIN_ROOT%\System32;%_WIN_ROOT%;%_WIN_ROOT%\System32\Wbem;%_WIN_ROOT%\System32\WindowsPowerShell\v1.0"
if exist "%_WIN_ROOT%\Sysnative\cmd.exe" set "_WIN_SYS_PATH=%_WIN_ROOT%\Sysnative;%_WIN_ROOT%\Sysnative\WindowsPowerShell\v1.0;%_WIN_SYS_PATH%"
set "PATH=%MSYS2_UCRT64%\bin;%_WIN_SYS_PATH%"

set "LC_ALL="
set "LANG="
set "LANGUAGE=en"
set "LC_MESSAGES=C"
set "CC="
set "CXX="
set "CFLAGS="
set "CXXFLAGS="
set "CPPFLAGS="
set "LDFLAGS="
set "RCFLAGS="
set "WINDRES="
set "MAKEFLAGS="
set "NINJAFLAGS="
set "CMAKE_BUILD_PARALLEL_LEVEL="
set "CMAKE_GENERATOR="
set "CMAKE_GENERATOR_PLATFORM="
set "CMAKE_GENERATOR_TOOLSET="
set "CMAKE_GENERATOR_INSTANCE="
set "CMAKE_TOOLCHAIN_FILE="
set "CMAKE_PREFIX_PATH="
set "CMAKE_INSTALL_PREFIX="
set "CMAKE_C_FLAGS="
set "CMAKE_CXX_FLAGS="
set "CMAKE_EXE_LINKER_FLAGS="
set "PKG_CONFIG_PATH="
set "PKG_CONFIG_LIBDIR="
set "QTDIR="
set "QT_SELECT="
set "QT_PLUGIN_PATH="
set "QT_QPA_PLATFORM_PLUGIN_PATH="
set "QML_IMPORT_PATH="
set "QML2_IMPORT_PATH="
set "_MSYS2_CMAKE=%MSYS2_UCRT64:\=/%"

set "_SYS_DRIVE=%SystemDrive%"
if not defined _SYS_DRIVE set "_SYS_DRIVE=C:"
set "_SYS_DRIVE=%_SYS_DRIVE:"=%"
if not "%_SYS_DRIVE:~1,1%"==":" set "_SYS_DRIVE=C:"
set "_SYS_DRIVE=%_SYS_DRIVE:~0,2%"

call :try_create_work_tmp "%_SYS_DRIVE%"
if defined WORK_TMP_DIR goto :work_tmp_ready

echo [ERROR] Failed to create dedicated temporary build folder at system drive root ^("%_SYS_DRIVE%\"^).
echo Right-click build_win_x64.bat and select "Run as administrator".
goto :fail_exit

:work_tmp_ready
set "INNER_TMP_DIR=%WORK_TMP_DIR%\tmp"
mkdir "%INNER_TMP_DIR%" >nul 2>&1
if exist "%INNER_TMP_DIR%\" goto :inner_tmp_ok
echo [ERROR] Failed to create internal temporary directory: "%INNER_TMP_DIR%"
goto :fail_exit

:inner_tmp_ok
set "TEMP=%INNER_TMP_DIR%"
set "TMP=%INNER_TMP_DIR%"
set "TMPDIR=%INNER_TMP_DIR%"

if exist "%LEGACY_BUILD_DIR%" rmdir /s /q "%LEGACY_BUILD_DIR%"
if not exist "%LEGACY_BUILD_DIR%" goto :clean_legacy_build_ok
echo [ERROR] Failed to remove previous build directory ^(files may be in use^): "%LEGACY_BUILD_DIR%"
goto :fail_exit
:clean_legacy_build_ok

if exist "%LEGACY_UNPACKED_DIR%" rmdir /s /q "%LEGACY_UNPACKED_DIR%"
if not exist "%LEGACY_UNPACKED_DIR%" goto :clean_legacy_dist_ok
echo [ERROR] Failed to remove previous unpacked distribution directory ^(close running Raw2DDManager.exe if open^): "%LEGACY_UNPACKED_DIR%"
goto :fail_exit
:clean_legacy_dist_ok

set "SRC_WORK_DIR=%WORK_TMP_DIR%\src"
set "BUILD_DIR=%WORK_TMP_DIR%\build"
set "STAGE_DIR=%WORK_TMP_DIR%\stage\%PKG_NAME%"
set "TMP_OUT_ZIP=%WORK_TMP_DIR%\%PKG_NAME%.zip"
set "_WORK_TMP_CMAKE=%WORK_TMP_DIR:\=/%"
set "_SRC_WORK_CMAKE=%SRC_WORK_DIR:\=/%"
set "_BUILD_DIR_CMAKE=%BUILD_DIR:\=/%"

echo [1/4] Preparing system-drive temporary workspace ^("%WORK_TMP_DIR%"^) and compiling Release build...
mkdir "%SRC_WORK_DIR%"
if not exist "%SRC_WORK_DIR%\" goto :src_stage_fail
copy /y "%PROJECT_DIR%\CMakeLists.txt" "%SRC_WORK_DIR%\CMakeLists.txt" >nul
if errorlevel 1 goto :src_stage_fail
"%_XCOPY_EXE%" /e /i /y /q /r "%PROJECT_DIR%\include" "%SRC_WORK_DIR%\include" >nul
if errorlevel 1 goto :src_stage_fail
"%_XCOPY_EXE%" /e /i /y /q /r "%PROJECT_DIR%\src" "%SRC_WORK_DIR%\src" >nul
if errorlevel 1 goto :src_stage_fail
"%_XCOPY_EXE%" /e /i /y /q /r "%PROJECT_DIR%\win" "%SRC_WORK_DIR%\win" >nul
if errorlevel 1 goto :src_stage_fail
if not exist "%SRC_WORK_DIR%\CMakeLists.txt" goto :src_stage_fail
if not exist "%SRC_WORK_DIR%\src\main.cpp" goto :src_stage_fail
if not exist "%SRC_WORK_DIR%\win\app.rc" goto :src_stage_fail
if not exist "%SRC_WORK_DIR%\win\app.manifest" goto :src_stage_fail
if not exist "%SRC_WORK_DIR%\win\deploy_deps.ps1" goto :src_stage_fail
goto :src_stage_ok

:src_stage_fail
echo [ERROR] Failed to stage source files into temporary build workspace.
goto :fail_exit

:src_stage_ok
"%MSYS2_UCRT64%\bin\cmake.exe" -S "%_SRC_WORK_CMAKE%" -B "%_BUILD_DIR_CMAKE%" -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=%_MSYS2_CMAKE%" "-DCMAKE_CXX_COMPILER=%_MSYS2_CMAKE%/bin/g++.exe" "-DCMAKE_RC_COMPILER=%_MSYS2_CMAKE%/bin/windres.exe" "-DCMAKE_MAKE_PROGRAM=%_MSYS2_CMAKE%/bin/ninja.exe" "-DCMAKE_CXX_FLAGS=-ffile-prefix-map=%_WORK_TMP_CMAKE%=." "-DCMAKE_EXE_LINKER_FLAGS=-Wl,-s"
if not errorlevel 1 goto :cmake_cfg_ok
echo [ERROR] CMake configuration failed.
goto :fail_exit

:cmake_cfg_ok
"%MSYS2_UCRT64%\bin\cmake.exe" --build "%_BUILD_DIR_CMAKE%" -j
if not errorlevel 1 goto :cmake_bld_check
echo [ERROR] Compilation failed.
goto :fail_exit

:cmake_bld_check
if exist "%BUILD_DIR%\Raw2DDManager.exe" goto :cmake_bld_ok
echo [ERROR] Compiled executable was not produced: "%BUILD_DIR%\Raw2DDManager.exe"
goto :fail_exit

:cmake_bld_ok
echo [2/4] Staging runtime and bundling minimal Qt6 plugin / required DLLs ^(deploy_deps.ps1^)...
mkdir "%STAGE_DIR%"
if exist "%STAGE_DIR%\" goto :stage_dir_ok
echo [ERROR] Failed to create staging directory: "%STAGE_DIR%"
goto :fail_exit

:stage_dir_ok
copy /y "%BUILD_DIR%\Raw2DDManager.exe" "%STAGE_DIR%\Raw2DDManager.exe" >nul
if not errorlevel 1 goto :copy_exe_ok
echo [ERROR] Failed to copy executable to: "%STAGE_DIR%\Raw2DDManager.exe"
goto :fail_exit

:copy_exe_ok
set "PS_DEPLOY_SCRIPT=%SRC_WORK_DIR%\win\deploy_deps.ps1"
set "PS_EXE_PATH=%STAGE_DIR%\Raw2DDManager.exe"
set "PS_MINGW_BIN=%MSYS2_UCRT64%\bin"
"%_PS_EXE%" -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference = 'Stop'; $global:LASTEXITCODE = 0; $sb = [ScriptBlock]::Create((Get-Content -LiteralPath $env:PS_DEPLOY_SCRIPT -Raw -Encoding UTF8)); & $sb -ExePath $env:PS_EXE_PATH -MingwBin $env:PS_MINGW_BIN; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }; exit 0"
if not errorlevel 1 goto :deploy_deps_ok
echo [ERROR] Dependency DLL deployment failed.
goto :fail_exit

:deploy_deps_ok
if exist "%STAGE_DIR%\platforms\qwindows.dll" goto :qwindows_ok
echo [ERROR] Required platform plugin platforms\qwindows.dll is missing.
goto :fail_exit

:qwindows_ok
echo [3/4] Generating qt.conf and bundling license / manual documents...
>"%STAGE_DIR%\qt.conf" echo [Paths]
>>"%STAGE_DIR%\qt.conf" echo Prefix = .
>>"%STAGE_DIR%\qt.conf" echo Plugins = .
if exist "%STAGE_DIR%\qt.conf" goto :qtconf_ok
echo [ERROR] Failed to generate configuration file: "%STAGE_DIR%\qt.conf"
goto :fail_exit

:qtconf_ok
copy /y "%PROJECT_DIR%\LICENSE" "%STAGE_DIR%\LICENSE" >nul
if errorlevel 1 goto :license_copy_fail
copy /y "%PROJECT_DIR%\README.md" "%STAGE_DIR%\README.md" >nul
if errorlevel 1 goto :license_copy_fail
copy /y "%PROJECT_DIR%\MANUAL.md" "%STAGE_DIR%\MANUAL.md" >nul
if errorlevel 1 goto :license_copy_fail
"%_XCOPY_EXE%" /e /i /y /q /r "%PROJECT_DIR%\licenses" "%STAGE_DIR%\licenses" >nul
if errorlevel 1 goto :license_copy_fail
if not exist "%STAGE_DIR%\LICENSE" goto :license_copy_fail
if not exist "%STAGE_DIR%\README.md" goto :license_copy_fail
if not exist "%STAGE_DIR%\MANUAL.md" goto :license_copy_fail
if not exist "%STAGE_DIR%\licenses\LICENSE.LGPLv3.txt" goto :license_copy_fail
if not exist "%STAGE_DIR%\licenses\LICENSE.GPLv3.txt" goto :license_copy_fail
if not exist "%STAGE_DIR%\licenses\THIRD_PARTY_LICENSES.txt" goto :license_copy_fail
goto :license_copy_ok

:license_copy_fail
echo [ERROR] Failed to bundle required license or documentation files.
goto :fail_exit

:license_copy_ok
echo [4/4] Creating release ZIP archive, verifying decompressed streams, and cleaning temporary files...
set "PS_STAGE_DIR=%STAGE_DIR%"
set "PS_PKG_NAME=%PKG_NAME%"
set "PS_TMP_ZIP=%TMP_OUT_ZIP%"
"%_PS_EXE%" -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference = 'Stop'; Add-Type -AssemblyName System.IO.Compression; Add-Type -AssemblyName System.IO.Compression.FileSystem; $stageDir = (Get-Item -LiteralPath $env:PS_STAGE_DIR -Force).FullName.TrimEnd('\'); $pkgName = $env:PS_PKG_NAME; $tmpZip = $env:PS_TMP_ZIP; if ([System.IO.File]::Exists($tmpZip)) { [System.IO.File]::Delete($tmpZip) }; $expectedHashes = @{}; $sha = [System.Security.Cryptography.SHA256]::Create(); try { $fs = [System.IO.File]::Open($tmpZip, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None); try { $za = New-Object System.IO.Compression.ZipArchive($fs, [System.IO.Compression.ZipArchiveMode]::Create, $false); try { $pfxLen = $stageDir.Length + 1; $files = @(Get-ChildItem -LiteralPath $stageDir -Recurse -File -Force | Sort-Object FullName); if ($files.Count -eq 0) { throw 'No files in staging directory' }; foreach ($f in $files) { $rel = $f.FullName.Substring($pfxLen) -replace '\\', '/'; $entName = ($pkgName + '/' + $rel); $inFs = [System.IO.File]::OpenRead($f.FullName); try { $expectedHashes[$entName] = [System.BitConverter]::ToString($sha.ComputeHash($inFs)) } finally { $inFs.Dispose() }; [void][System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($za, $f.FullName, $entName, [System.IO.Compression.CompressionLevel]::Optimal) } } finally { $za.Dispose() } } finally { $fs.Dispose() }; $zr = [System.IO.Compression.ZipFile]::OpenRead($tmpZip); try { if ($zr.Entries.Count -ne $expectedHashes.Count) { throw ('ZIP entry count mismatch: ' + $zr.Entries.Count + ' vs ' + $expectedHashes.Count) }; foreach ($req in @('/Raw2DDManager.exe', '/platforms/qwindows.dll', '/Qt6Core.dll', '/Qt6Gui.dll', '/Qt6Widgets.dll', '/zlib1.dll', '/qt.conf', '/LICENSE', '/README.md', '/MANUAL.md', '/licenses/LICENSE.LGPLv3.txt', '/licenses/LICENSE.GPLv3.txt', '/licenses/THIRD_PARTY_LICENSES.txt')) { $e = $zr.GetEntry($pkgName + $req); if ($null -eq $e -or $e.Length -le 0) { throw ('Missing or empty ZIP entry: ' + $pkgName + $req) } }; foreach ($entry in $zr.Entries) { if (-not $expectedHashes.ContainsKey($entry.FullName)) { throw ('Unexpected ZIP entry: ' + $entry.FullName) }; $es = $entry.Open(); try { $actualHash = [System.BitConverter]::ToString($sha.ComputeHash($es)) } finally { $es.Dispose() }; if ($actualHash -ne $expectedHashes[$entry.FullName]) { throw ('Corrupt ZIP stream or hash mismatch: ' + $entry.FullName) } } } finally { $zr.Dispose() } } finally { $sha.Dispose() }; exit 0"
if not errorlevel 1 goto :zip_create_ok
echo [ERROR] Failed to create or verify release ZIP archive.
goto :fail_exit

:zip_create_ok
if not exist "%DIST_ROOT%\" mkdir "%DIST_ROOT%"
if exist "%DIST_ROOT%\" goto :dist_root_ok
echo [ERROR] Failed to create dist directory: "%DIST_ROOT%"
goto :fail_exit

:dist_root_ok
if exist "%DIST_ZIP%" del /f /q "%DIST_ZIP%"
if not exist "%DIST_ZIP%" goto :old_zip_cleared
echo [ERROR] Failed to replace previous output ZIP archive ^(file may be locked^): "%DIST_ZIP%"
goto :fail_exit

:old_zip_cleared
set "_DIST_ZIP_ACTIVE=1"
copy /y "%TMP_OUT_ZIP%" "%DIST_ZIP%" >nul
if not errorlevel 1 goto :zip_copy_ok
echo [ERROR] Failed to write output ZIP archive to: "%DIST_ZIP%"
goto :fail_exit

:zip_copy_ok
if exist "%DIST_ZIP%" goto :zip_exists_ok
echo [ERROR] Output ZIP archive was not found at: "%DIST_ZIP%"
goto :fail_exit

:zip_exists_ok
set "_DIST_ZIP_ACTIVE=0"
call :remove_work_tmp
if not defined WORK_TMP_DIR goto :tmp_cleanup_verified
echo [ERROR] Temporary build workspace could not be completely removed ^(file lock^): "%WORK_TMP_DIR%"
echo.
set /p "_DUMMY=Press Enter to close... "
exit /b 1

:tmp_cleanup_verified
echo.
echo ============================================================
echo  [OK] Windows x64 Release Build Completed
echo  Temporary build files: deleted
echo  Output ZIP: "%DIST_ZIP%"
echo ============================================================
echo.
set /p "_DUMMY=Press Enter to close... "
exit /b 0

:fail_exit
call :remove_work_tmp
if defined WORK_TMP_DIR echo [WARN] Residual temporary folder could not be deleted ^(close locking apps and remove manually^): "%WORK_TMP_DIR%"
if "%_DIST_ZIP_ACTIVE%"=="1" if exist "%DIST_ZIP%" del /f /q "%DIST_ZIP%" >nul 2>&1
echo.
set /p "_DUMMY=Press Enter to close... "
exit /b 1

:try_create_work_tmp
set "_TRY_BASE=%~1"
if not defined _TRY_BASE exit /b 1
if not exist "%_TRY_BASE%\" exit /b 1
set "_TRY_IDX=0"
:try_create_loop
set /a "_TRY_IDX+=1"
set "_CAND_DIR=%_TRY_BASE%\raw2dd_win_build_%RANDOM%_%RANDOM%_%_TRY_IDX%"
if exist "%_CAND_DIR%" goto :try_create_next
mkdir "%_CAND_DIR%" >nul 2>&1
if not exist "%_CAND_DIR%\" goto :try_create_next
2>nul >"%_CAND_DIR%\.write_probe" echo ok
if exist "%_CAND_DIR%\.write_probe" goto :try_probe_ok
rmdir /s /q "%_CAND_DIR%" >nul 2>&1
goto :try_create_next
:try_probe_ok
del /f /q "%_CAND_DIR%\.write_probe" >nul 2>&1
set "WORK_TMP_DIR=%_CAND_DIR%"
exit /b 0
:try_create_next
if %_TRY_IDX% LSS 15 goto :try_create_loop
exit /b 1

:remove_work_tmp
if "%_HAS_ORIG_TEMP%"=="1" set "TEMP=%_ORIG_TEMP%"
if not "%_HAS_ORIG_TEMP%"=="1" set "TEMP="
if "%_HAS_ORIG_TMP%"=="1" set "TMP=%_ORIG_TMP%"
if not "%_HAS_ORIG_TMP%"=="1" set "TMP="
set "TMPDIR="
if not defined WORK_TMP_DIR exit /b 0
if not exist "%WORK_TMP_DIR%" goto :remove_work_tmp_cleared
set "_RM_TRY=0"
:remove_work_tmp_loop
set /a "_RM_TRY+=1"
if exist "%_WIN_ROOT%\System32\attrib.exe" "%_WIN_ROOT%\System32\attrib.exe" -r -s -h "%WORK_TMP_DIR%\*" /s /d >nul 2>&1
rmdir /s /q "%WORK_TMP_DIR%" >nul 2>&1
if not exist "%WORK_TMP_DIR%" goto :remove_work_tmp_cleared
if %_RM_TRY% GEQ 5 exit /b 1
if exist "%_WIN_ROOT%\System32\ping.exe" "%_WIN_ROOT%\System32\ping.exe" -n 2 127.0.0.1 >nul 2>&1
goto :remove_work_tmp_loop
:remove_work_tmp_cleared
set "WORK_TMP_DIR="
exit /b 0
