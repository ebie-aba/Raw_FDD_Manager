param(
    [string]$ExePath = "",
    [Alias("MsysBin")][string]$MingwBin = "",
    [string]$DistDir = ""
)

$ErrorActionPreference = "Stop"

function Fail-DeployDeps([string]$Message) {
    try {
        $host.UI.WriteErrorLine("[ERROR] $Message")
    } catch {
        [Console]::Error.WriteLine("[ERROR] $Message")
    }
    $global:LASTEXITCODE = 1
    exit 1
}

function Ensure-LiteralDirectory([string]$DirPath) {
    if (-not [System.IO.Directory]::Exists($DirPath)) {
        [void][System.IO.Directory]::CreateDirectory($DirPath)
    }
}

function Copy-LiteralFileForce([string]$SourcePath, [string]$DestPath) {
    $parent = [System.IO.Path]::GetDirectoryName($DestPath)
    if (-not [string]::IsNullOrWhiteSpace($parent)) {
        Ensure-LiteralDirectory $parent
    }
    if ([System.IO.File]::Exists($DestPath)) {
        try {
            $attrs = [System.IO.File]::GetAttributes($DestPath)
            if (($attrs -band [System.IO.FileAttributes]::ReadOnly) -ne 0) {
                [System.IO.File]::SetAttributes($DestPath, ($attrs -band (-bnot [System.IO.FileAttributes]::ReadOnly)))
            }
        } catch {}
    }
    [System.IO.File]::Copy($SourcePath, $DestPath, $true)
}

function Resolve-NormalizedPsPath([string]$RawPath) {
    if ([string]::IsNullOrWhiteSpace($RawPath)) { return "" }
    $cleaned = ($RawPath.Trim() -replace '/', '\')
    try {
        $cleaned = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($cleaned)
    } catch {
        try { $cleaned = [System.IO.Path]::GetFullPath($cleaned) } catch {}
    }
    return $cleaned
}

if (-not [string]::IsNullOrWhiteSpace($ExePath)) {
    $ExePath = Resolve-NormalizedPsPath $ExePath
}
if (-not [string]::IsNullOrWhiteSpace($DistDir)) {
    $DistDir = (Resolve-NormalizedPsPath $DistDir).TrimEnd('\')
}
if ([string]::IsNullOrWhiteSpace($DistDir) -and (-not [string]::IsNullOrWhiteSpace($ExePath))) {
    if (-not (Test-Path -LiteralPath $ExePath -PathType Leaf)) {
        Fail-DeployDeps "Target executable not found: $ExePath"
    }
    $exeItem = Get-Item -LiteralPath $ExePath -Force
    $ExePath = $exeItem.FullName
    $DistDir = $exeItem.DirectoryName
}
if ([string]::IsNullOrWhiteSpace($MingwBin) -or [string]::IsNullOrWhiteSpace($DistDir)) {
    Fail-DeployDeps "Specify MingwBin (or MsysBin) and ExePath (or DistDir)."
}
if (-not (Test-Path -LiteralPath $DistDir -PathType Container)) {
    Fail-DeployDeps "Distribution directory not found: $DistDir"
}
$DistDir = (Get-Item -LiteralPath $DistDir -Force).FullName

$msysBinClean = (Resolve-NormalizedPsPath $MingwBin).TrimEnd('\')
if (Test-Path -LiteralPath $msysBinClean -PathType Container) {
    $msysBinClean = (Get-Item -LiteralPath $msysBinClean -Force).FullName.TrimEnd('\')
}
if ($DistDir.TrimEnd('\').Equals($msysBinClean, [System.StringComparison]::OrdinalIgnoreCase)) {
    Fail-DeployDeps "DistDir cannot be the same path as MingwBin: $DistDir"
}

$objdump = [System.IO.Path]::Combine($msysBinClean, "objdump.exe")
if (-not (Test-Path -LiteralPath $objdump -PathType Leaf)) {
    Fail-DeployDeps "objdump.exe not found in: $MingwBin"
}

$savedEnvPath = $env:PATH
$savedLcAll = $env:LC_ALL
$savedLang = $env:LANG
$savedQtPluginPath = $env:QT_PLUGIN_PATH
$savedQtQpaPath = $env:QT_QPA_PLATFORM_PLUGIN_PATH
$hasSavedLcAll = Test-Path Env:\LC_ALL
$hasSavedLang = Test-Path Env:\LANG
$hasSavedQtPluginPath = Test-Path Env:\QT_PLUGIN_PATH
$hasSavedQtQpaPath = Test-Path Env:\QT_QPA_PLATFORM_PLUGIN_PATH
$savedProcessCwd = [System.IO.Directory]::GetCurrentDirectory()
$pushedDist = $false
$env:PATH = "$msysBinClean;$savedEnvPath"
$env:LC_ALL = "C"
$env:LANG = "C"
Remove-Item Env:\QT_PLUGIN_PATH -ErrorAction SilentlyContinue
Remove-Item Env:\QT_QPA_PLATFORM_PLUGIN_PATH -ErrorAction SilentlyContinue
try {

$msysPrefix = [System.IO.Path]::GetDirectoryName($msysBinClean)
$qwindowsSrc = ""
if (-not [string]::IsNullOrWhiteSpace($msysPrefix)) {
    foreach ($relPlug in @("share\qt6\plugins\platforms\qwindows.dll", "lib\qt6\plugins\platforms\qwindows.dll", "plugins\platforms\qwindows.dll")) {
        $cand = [System.IO.Path]::Combine($msysPrefix, $relPlug)
        if (Test-Path -LiteralPath $cand -PathType Leaf) { $qwindowsSrc = $cand; break }
    }
}
if ([string]::IsNullOrWhiteSpace($qwindowsSrc)) {
    foreach ($qtTool in @("qtpaths6.exe", "qtpaths.exe")) {
        $qtToolPath = [System.IO.Path]::Combine($msysBinClean, $qtTool)
        if (Test-Path -LiteralPath $qtToolPath -PathType Leaf) {
            $plugOut = $null
            $prevEapQt = $ErrorActionPreference
            $ErrorActionPreference = "Continue"
            try { $plugOut = & $qtToolPath --plugin-dir 2>$null } finally { $ErrorActionPreference = $prevEapQt }
            if ($plugOut) {
                $cand = [System.IO.Path]::Combine((($plugOut | Select-Object -First 1).Trim() -replace '/', '\'), "platforms\qwindows.dll")
                if (Test-Path -LiteralPath $cand -PathType Leaf) { $qwindowsSrc = $cand; break }
            }
        }
    }
}
$qwindowsPath = [System.IO.Path]::Combine($DistDir, "platforms\qwindows.dll")
if ([string]::IsNullOrWhiteSpace($qwindowsSrc) -and (-not (Test-Path -LiteralPath $qwindowsPath -PathType Leaf))) {
    Fail-DeployDeps "Required plugin platforms\qwindows.dll not found (check mingw-w64-ucrt-x86_64-qt6-base): $msysBinClean"
}

# Exclude Windows OS system DLLs and GPU driver DLLs even if optional packages (mesa / vulkan-loader) exist in MSYS2
$winSystemOrDriverDlls = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
foreach ($sysDll in @(
    "ntdll.dll", "kernel32.dll", "kernelbase.dll", "user32.dll", "gdi32.dll", "gdiplus.dll",
    "advapi32.dll", "shell32.dll", "shlwapi.dll", "shcore.dll", "ole32.dll", "oleaut32.dll",
    "comdlg32.dll", "comctl32.dll", "combase.dll", "rpcrt4.dll", "imm32.dll", "uxtheme.dll",
    "dwmapi.dll", "setupapi.dll", "cfgmgr32.dll", "ws2_32.dll", "iphlpapi.dll", "dnsapi.dll",
    "secur32.dll", "crypt32.dll", "bcrypt.dll", "bcryptprimitives.dll", "ncrypt.dll", "winmm.dll",
    "version.dll", "userenv.dll", "wtsapi32.dll", "netapi32.dll", "netutils.dll", "srvcli.dll",
    "wkscli.dll", "authz.dll", "mpr.dll", "powrprof.dll", "propsys.dll", "profapi.dll",
    "msvcrt.dll", "ucrtbase.dll", "dbghelp.dll",
    "opengl32.dll", "opengl32sw.dll", "glu32.dll", "vulkan-1.dll", "d3dcompiler_47.dll",
    "d3d9.dll", "d3d10.dll", "d3d11.dll", "d3d12.dll", "dxgi.dll", "d2d1.dll", "dwrite.dll", "dcomp.dll"
)) {
    [void]$winSystemOrDriverDlls.Add($sysDll)
}

function Test-IsExcludedSystemOrDriverDll([string]$DllFileName) {
    if ([string]::IsNullOrWhiteSpace($DllFileName)) { return $true }
    if ($winSystemOrDriverDlls.Contains($DllFileName)) { return $true }
    if ($DllFileName.StartsWith("api-ms-", [System.StringComparison]::OrdinalIgnoreCase)) { return $true }
    if ($DllFileName.StartsWith("ext-ms-", [System.StringComparison]::OrdinalIgnoreCase)) { return $true }
    return $false
}

$distDirPrefix = ($DistDir.TrimEnd('\') + '\')

function Convert-ToDistRelativeCliArg([string]$FullPath) {
    if ([string]::IsNullOrWhiteSpace($FullPath)) { return $FullPath }
    $norm = $FullPath
    try { $norm = [System.IO.Path]::GetFullPath($FullPath) } catch {}
    if ($norm.StartsWith($distDirPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        return (".\" + $norm.Substring($distDirPrefix.Length))
    }
    return $FullPath
}

function Get-DirectEagerImportedDllNames([string]$CliBinaryPath) {
    $result = New-Object 'System.Collections.Generic.List[string]'
    $rawLines = $null
    $exitCode = 0
    $prevEapLocal = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $global:LASTEXITCODE = 0
        $rawLines = & $objdump -p $CliBinaryPath 2>$null
        $exitCode = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEapLocal
    }
    if ($exitCode -ne 0 -or (-not $rawLines)) {
        Fail-DeployDeps "PE import inspection via objdump -p failed for: $CliBinaryPath"
    }

    $inDelaySection = $false
    $reDelayStart = '^\s*(?:There\s+is\s+a\s+delay[- ]?(?:load\s+)?import\s+table\b|(?:The\s+)?Delay[- ]?(?:Load\s+)?Import\s+(?:Tables?\b|Directory\s*:))'
    $reOtherTopSection = '^(?:There\s+is\s+(?:an?|no)\s+(?!delay)|The\s+(?!Delay)|PE\s+File\s+|Export\s+Tables?\b|Import\s+Tables?\b|TLS\s+Directory\b|Base\s+Relocation)'
    foreach ($ln in $rawLines) {
        if ($ln -match $reDelayStart) {
            $inDelaySection = $true
            continue
        }
        if ($inDelaySection -and ($ln -match $reOtherTopSection)) {
            $inDelaySection = $false
        }
        if ((-not $inDelaySection) -and ($ln -match '^\s*DLL Name:\s*([^\r\n]+)')) {
            $name = $matches[1].Trim()
            if (-not [string]::IsNullOrWhiteSpace($name)) { [void]$result.Add($name) }
        }
    }
    return ,$result
}

Push-Location -LiteralPath $DistDir
[System.IO.Directory]::SetCurrentDirectory($DistDir)
$pushedDist = $true
    # 1. Deploy only platforms\qwindows.dll and remove any other plugin directories (keep licenses if present)
    Get-ChildItem -LiteralPath $DistDir -Directory -Force -ErrorAction SilentlyContinue | ForEach-Object {
        if (($_.Name -ine "platforms") -and ($_.Name -ine "licenses")) {
            Remove-Item -LiteralPath $_.FullName -Recurse -Force
        }
    }
    $platformsDir = [System.IO.Path]::Combine($DistDir, "platforms")
    if (-not [string]::IsNullOrWhiteSpace($qwindowsSrc)) {
        Ensure-LiteralDirectory $platformsDir
        if (-not $qwindowsSrc.Equals($qwindowsPath, [System.StringComparison]::OrdinalIgnoreCase)) {
            Copy-LiteralFileForce -SourcePath $qwindowsSrc -DestPath $qwindowsPath
        }
    }
    Get-ChildItem -LiteralPath $platformsDir -Force -ErrorAction SilentlyContinue | ForEach-Object {
        if ($_.Name -ine "qwindows.dll") { Remove-Item -LiteralPath $_.FullName -Recurse -Force }
    }
    if (-not (Test-Path -LiteralPath $qwindowsPath -PathType Leaf)) {
        Fail-DeployDeps "Failed to deploy required plugin platforms\qwindows.dll: $qwindowsPath"
    }

    # 2. Compute BFS reachable set of eager-imported DLLs starting from main .exe and platforms\qwindows.dll
    Write-Host "  -> Resolving reachable required DLLs via objdump -p..."
    $copied = 0
    $reachableDllNames = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    $visitedFiles = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    $queue = New-Object 'System.Collections.Generic.Queue[string]'
    $rootSeeds = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)

    if ((-not [string]::IsNullOrWhiteSpace($ExePath)) -and (Test-Path -LiteralPath $ExePath -PathType Leaf)) {
        $fullExe = (Get-Item -LiteralPath $ExePath -Force).FullName
        [void]$rootSeeds.Add($fullExe)
        $queue.Enqueue($fullExe)
    }
    Get-ChildItem -LiteralPath $DistDir -Filter "*.exe" -File -Force -ErrorAction SilentlyContinue | ForEach-Object {
        if ($rootSeeds.Add($_.FullName)) { $queue.Enqueue($_.FullName) }
    }
    if ($rootSeeds.Count -eq 0) {
        Fail-DeployDeps "No executable (.exe) found in distribution directory: $DistDir"
    }
    [void]$rootSeeds.Add($qwindowsPath)
    $queue.Enqueue($qwindowsPath)

    while ($queue.Count -gt 0) {
        $target = $queue.Dequeue()
        if (-not $visitedFiles.Add($target)) { continue }
        $cliTarget = Convert-ToDistRelativeCliArg $target
        $eagerDlls = Get-DirectEagerImportedDllNames -CliBinaryPath $cliTarget
        if ($rootSeeds.Contains($target) -and $eagerDlls.Count -eq 0) {
            Fail-DeployDeps "Failed to extract any imported DLLs from seed binary: $target"
        }
        foreach ($dllName in $eagerDlls) {
            if (Test-IsExcludedSystemOrDriverDll $dllName) { continue }
            $src = [System.IO.Path]::Combine($msysBinClean, $dllName)
            if ((Test-Path -LiteralPath $src -PathType Leaf) -and $reachableDllNames.Add($dllName)) {
                $dst = [System.IO.Path]::Combine($DistDir, $dllName)
                Copy-LiteralFileForce -SourcePath $src -DestPath $dst
                $copied++
                $queue.Enqueue($dst)
            }
        }
    }

    # 3. Remove any unreachable / stale DLLs in the root distribution directory
    $pruned = 0
    Get-ChildItem -LiteralPath $DistDir -Filter "*.dll" -File -Force -ErrorAction SilentlyContinue | ForEach-Object {
        if (-not $reachableDllNames.Contains($_.Name)) {
            Remove-Item -LiteralPath $_.FullName -Force
            $pruned++
        }
    }

    # 4. Assert zero forbidden / GPL-only / unwanted Qt modules are present
    $forbiddenPatterns = @(
        "Qt6VirtualKeyboard*.dll",
        "Qt6Qml*.dll",
        "Qt6Quick*.dll",
        "Qt6Network*.dll",
        "Qt6Pdf*.dll",
        "Qt6WebEngine*.dll"
    )
    $forbiddenFound = @()
    foreach ($pat in $forbiddenPatterns) {
        Get-ChildItem -LiteralPath $DistDir -Recurse -File -Force -Filter $pat -ErrorAction SilentlyContinue | ForEach-Object {
            $forbiddenFound += $_.Name
        }
    }
    if ($forbiddenFound.Count -gt 0) {
        Fail-DeployDeps ("Forbidden or unwanted Qt module detected: " + (($forbiddenFound | Sort-Object -Unique) -join ", "))
    }

    # 5. Verify required core runtime DLLs exist
    $requiredDlls = @("Qt6Core.dll", "Qt6Gui.dll", "Qt6Widgets.dll", "libstdc++-6.dll", "libgcc_s_seh-1.dll", "libwinpthread-1.dll", "zlib1.dll")
    $missingDlls = @()
    foreach ($req in $requiredDlls) {
        if (-not (Test-Path -LiteralPath ([System.IO.Path]::Combine($DistDir, $req)) -PathType Leaf)) { $missingDlls += $req }
    }
    if ($missingDlls.Count -gt 0) {
        Fail-DeployDeps ("Missing required runtime DLLs: " + ($missingDlls -join ", "))
    }

    # 6. Verify all .exe and .dll binaries (including platforms\qwindows.dll) have zero unresolved eager imports
    $sys32Dir = [Environment]::GetFolderPath('System')
    $winRootDir = [Environment]::GetFolderPath('Windows')
    $sysnativeDir = if (-not [string]::IsNullOrWhiteSpace($winRootDir)) { [System.IO.Path]::Combine($winRootDir, "Sysnative") } else { "" }
    $downlevelDir = if (-not [string]::IsNullOrWhiteSpace($sys32Dir)) { [System.IO.Path]::Combine($sys32Dir, "downlevel") } else { "" }
    $unresolvedSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    $allDistBinaries = Get-ChildItem -LiteralPath $DistDir -Recurse -File -Force | Where-Object {
        $_.Extension -ieq ".exe" -or $_.Extension -ieq ".dll"
    }
    foreach ($binFile in $allDistBinaries) {
        $relBin = Convert-ToDistRelativeCliArg $binFile.FullName
        $eagerDlls = Get-DirectEagerImportedDllNames -CliBinaryPath $relBin
        foreach ($impDll in $eagerDlls) {
            if (Test-IsExcludedSystemOrDriverDll $impDll) { continue }
            if (Test-Path -LiteralPath ([System.IO.Path]::Combine($DistDir, $impDll)) -PathType Leaf) { continue }
            if (Test-Path -LiteralPath ([System.IO.Path]::Combine($binFile.DirectoryName, $impDll)) -PathType Leaf) { continue }
            $inMsys = Test-Path -LiteralPath ([System.IO.Path]::Combine($msysBinClean, $impDll)) -PathType Leaf
            $inSys32 = (-not [string]::IsNullOrWhiteSpace($sys32Dir)) -and (Test-Path -LiteralPath ([System.IO.Path]::Combine($sys32Dir, $impDll)) -PathType Leaf)
            $inSysnative = (-not [string]::IsNullOrWhiteSpace($sysnativeDir)) -and (Test-Path -LiteralPath ([System.IO.Path]::Combine($sysnativeDir, $impDll)) -PathType Leaf)
            $inDownlevel = (-not [string]::IsNullOrWhiteSpace($downlevelDir)) -and (Test-Path -LiteralPath ([System.IO.Path]::Combine($downlevelDir, $impDll)) -PathType Leaf)
            $inWinRoot = (-not [string]::IsNullOrWhiteSpace($winRootDir)) -and (Test-Path -LiteralPath ([System.IO.Path]::Combine($winRootDir, $impDll)) -PathType Leaf)
            if ($inMsys -or ((-not $inSys32) -and (-not $inSysnative) -and (-not $inDownlevel) -and (-not $inWinRoot))) {
                [void]$unresolvedSet.Add("$($binFile.Name) -> $impDll")
            }
        }
    }
    if ($unresolvedSet.Count -gt 0) {
        $unresolvedList = @($unresolvedSet) | Sort-Object
        Fail-DeployDeps ("Unbundled dependency DLLs detected: " + ($unresolvedList -join "; "))
    }

    Write-Host "  -> DLL deployment complete: $copied copied / $pruned unused removed"
} finally {
    if ($pushedDist) { Pop-Location }
    try {
        if ((-not [string]::IsNullOrWhiteSpace($savedProcessCwd)) -and (Test-Path -LiteralPath $savedProcessCwd -PathType Container)) {
            [System.IO.Directory]::SetCurrentDirectory($savedProcessCwd)
        }
    } catch {}
    $env:PATH = $savedEnvPath
    if ($hasSavedLcAll) { $env:LC_ALL = $savedLcAll } else { Remove-Item Env:\LC_ALL -ErrorAction SilentlyContinue }
    if ($hasSavedLang)  { $env:LANG  = $savedLang }  else { Remove-Item Env:\LANG  -ErrorAction SilentlyContinue }
    if ($hasSavedQtPluginPath) { $env:QT_PLUGIN_PATH = $savedQtPluginPath } else { Remove-Item Env:\QT_PLUGIN_PATH -ErrorAction SilentlyContinue }
    if ($hasSavedQtQpaPath)    { $env:QT_QPA_PLATFORM_PLUGIN_PATH = $savedQtQpaPath } else { Remove-Item Env:\QT_QPA_PLATFORM_PLUGIN_PATH -ErrorAction SilentlyContinue }
}
$global:LASTEXITCODE = 0
exit 0
