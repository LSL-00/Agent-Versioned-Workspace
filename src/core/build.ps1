param(
    [ValidateSet('Auto', 'MSVC', 'MinGW')][string] $Toolchain = 'Auto',
    [string] $OutputDirectory
)

$ErrorActionPreference = 'Stop'
$project = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path

function Find-VcVars64 {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere) {
        $installs = & $vswhere -all -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        foreach ($inst in $installs) {
            $vc = Join-Path $inst 'VC\Auxiliary\Build\vcvars64.bat'
            if (Test-Path -LiteralPath $vc) { return $vc }
        }
    }
    foreach ($candidate in @(
        'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat',
        'D:\Program Files (x86)\VS\Community\VC\Auxiliary\Build\vcvars64.bat'
    )) {
        if (Test-Path -LiteralPath $candidate) { return $candidate }
    }
    return $null
}

$selected = $Toolchain
if ($selected -eq 'Auto') {
    if (Get-Command g++ -ErrorAction SilentlyContinue) {
        $selected = 'MinGW'
    } elseif ((Get-Command cl.exe -ErrorAction SilentlyContinue) -or (Find-VcVars64)) {
        $selected = 'MSVC'
    } else {
        throw 'Neither MinGW-w64 g++ nor Visual Studio MSVC x64 toolchain was found.'
    }
}

if (-not $OutputDirectory) {
    $OutputDirectory = Join-Path $project ('build\core-' + $selected.ToLowerInvariant())
}
$buildPath = (New-Item -ItemType Directory -Force -Path $OutputDirectory).FullName

$sqliteSrc = Join-Path $project 'third_party\sqlite\sqlite3.c'
$sqliteHdr = Join-Path $project 'third_party\sqlite\sqlite3.h'
$coreSources = @(
    (Join-Path $project 'src\core\sha256.cpp'),
    (Join-Path $project 'src\core\diff_engine.cpp'),
    (Join-Path $project 'src\core\sqlite_workspace.cpp')
)
$cliSrc = Join-Path $project 'src\core\core_cli.cpp'
$unitTestSrc = Join-Path $project 'tests\core_unit_tests.cpp'

if ($selected -eq 'MinGW') {
    $sqliteObj = Join-Path $buildPath 'sqlite3.o'
    $stampFile = Join-Path $buildPath 'sqlite3.stamp'
    $stamp = 'mingw|' + (& gcc --version | Select-Object -First 1) + '|' + (Get-Item $sqliteSrc).LastWriteTimeUtc.Ticks + '|' + (Get-Item $sqliteHdr).LastWriteTimeUtc.Ticks
    if (-not (Test-Path -LiteralPath $sqliteObj) -or -not (Test-Path -LiteralPath $stampFile) -or ((Get-Content -Raw $stampFile) -ne $stamp)) {
        Write-Host "[build:MinGW] Compiling SQLite 3.54.1 -> $sqliteObj"
        & gcc -O2 -w -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS5 -c $sqliteSrc -o $sqliteObj
        if ($LASTEXITCODE -ne 0) { throw 'SQLite compilation failed.' }
        Set-Content -NoNewline -LiteralPath $stampFile -Value $stamp
    }
    $cliExe = Join-Path $buildPath 'proj62_core.exe'
    Write-Host "[build:MinGW] Building $cliExe"
    & g++ -std=c++20 -O2 -Wall -Wextra -Werror -DNOMINMAX -municode $cliSrc @coreSources $sqliteObj -ladvapi32 -o $cliExe
    if ($LASTEXITCODE -ne 0) { throw 'proj62_core build failed.' }

    if (Test-Path -LiteralPath $unitTestSrc) {
        $unitExe = Join-Path $buildPath 'core_unit_tests.exe'
        Write-Host "[build:MinGW] Building $unitExe"
        & g++ -std=c++20 -O2 -Wall -Wextra -Werror -DNOMINMAX $unitTestSrc @coreSources $sqliteObj -ladvapi32 -o $unitExe
        if ($LASTEXITCODE -ne 0) { throw 'core_unit_tests build failed.' }
    }
    Get-Item -LiteralPath $cliExe
} else {
    $vcvars = Find-VcVars64
    if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
        if (-not $vcvars) { throw 'MSVC cl.exe / vcvars64.bat not found.' }
        # Import vcvars64 environment into this PowerShell process via a tiny temp wrapper
        # (containing ONLY Visual Studio's vcvars64 path, NEVER repo/build paths) so cl.exe
        # runs directly with native Win32 UTF-16 arguments under Unicode checkout/output paths.
        $vcWrapper = Join-Path ([System.IO.Path]::GetTempPath()) ("proj62_vcvars_" + $PID + ".cmd")
        try {
            Set-Content -Encoding ascii -LiteralPath $vcWrapper -Value ("@echo off`r`ncall `"" + $vcvars + "`" >nul || exit /b 1`r`nset`r`n")
            $envDump = & cmd.exe /d /c $vcWrapper
            if ($LASTEXITCODE -ne 0) { throw "Failed to initialize MSVC environment via $vcvars" }
        } finally {
            Remove-Item -Force -ErrorAction SilentlyContinue -LiteralPath $vcWrapper
        }
        foreach ($line in $envDump) {
            $eq = $line.IndexOf('=')
            if ($eq -gt 0) {
                $k = $line.Substring(0, $eq)
                $v = $line.Substring($eq + 1)
                Set-Item -Path ("Env:" + $k) -Value $v
            }
        }
    }
    $sqliteObj = Join-Path $buildPath 'sqlite3.obj'
    $stampFile = Join-Path $buildPath 'sqlite3.stamp'
    $cliExe = Join-Path $buildPath 'proj62_core.exe'
    $unitExe = Join-Path $buildPath 'core_unit_tests.exe'

    $stamp = 'msvc-x64|' + (Get-Item -LiteralPath $sqliteSrc).LastWriteTimeUtc.Ticks + '|' + (Get-Item -LiteralPath $sqliteHdr).LastWriteTimeUtc.Ticks
    $needSqlite = (-not (Test-Path -LiteralPath $sqliteObj)) -or (-not (Test-Path -LiteralPath $stampFile)) -or ((Get-Content -Raw -LiteralPath $stampFile) -ne $stamp)

    Push-Location -LiteralPath $buildPath
    try {
        if ($needSqlite) {
            Write-Host "[build:MSVC] Compiling SQLite 3.54.1 -> $sqliteObj"
            & cl.exe /nologo /TC /O2 /MD /w /DSQLITE_THREADSAFE=1 /DSQLITE_ENABLE_FTS5 /c $sqliteSrc ("/Fo" + $sqliteObj)
            if ($LASTEXITCODE -ne 0) { throw 'SQLite MSVC compilation failed.' }
            Set-Content -NoNewline -LiteralPath $stampFile -Value $stamp
        }
        Write-Host "[build:MSVC] Building $cliExe"
        & cl.exe /nologo /std:c++20 /O2 /MD /EHsc /utf-8 /W4 /WX /DNOMINMAX $cliSrc @coreSources $sqliteObj advapi32.lib ("/Fe:" + $cliExe)
        if ($LASTEXITCODE -ne 0) { throw 'proj62_core MSVC build failed.' }
        if (Test-Path -LiteralPath $unitTestSrc) {
            Write-Host "[build:MSVC] Building $unitExe"
            & cl.exe /nologo /std:c++20 /O2 /MD /EHsc /utf-8 /W4 /WX /DNOMINMAX $unitTestSrc @coreSources $sqliteObj advapi32.lib ("/Fe:" + $unitExe)
            if ($LASTEXITCODE -ne 0) { throw 'core_unit_tests MSVC build failed.' }
        }
    } finally {
        Pop-Location
    }
    Get-Item -LiteralPath $cliExe
}
