param(
    [string] $IncludeDirectory,
    [string] $OutputDirectory = (Join-Path $PSScriptRoot '..\..\build\windows-fs')
)

$ErrorActionPreference = 'Stop'
if (-not $IncludeDirectory) {
    $install = Get-ItemPropertyValue 'HKLM:\SOFTWARE\WOW6432Node\WinFsp','HKLM:\SOFTWARE\WinFsp' -Name InstallDir -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $install) { $install = Join-Path ${env:ProgramFiles(x86)} 'WinFsp' }
    $IncludeDirectory = Join-Path $install 'inc'
}
$includePath = (Resolve-Path -LiteralPath $IncludeDirectory).Path
if (-not (Test-Path -LiteralPath (Join-Path $includePath 'winfsp\winfsp.h'))) {
    throw 'WinFsp SDK header not found. Install Developer files or supply the v2.1 include directory.'
}

$buildPath = (New-Item -ItemType Directory -Force -Path $OutputDirectory).FullName
$definition = Join-Path $buildPath 'winfsp-import.def'
$library = Join-Path $buildPath 'libwinfsp-import.a'
$executable = Join-Path $buildPath 'proj62_mount.exe'
@"
LIBRARY winfsp-x64.dll
EXPORTS
    FspFileSystemAddDirInfo
    FspFileSystemCreate
    FspFileSystemDelete
    FspFileSystemGetOperationContext
    FspFileSystemSetMountPoint
    FspFileSystemStartDispatcher
    FspFileSystemStopDispatcher
"@ | Set-Content -Encoding ascii -LiteralPath $definition

& dlltool -m i386:x86-64 -d $definition -l $library
if ($LASTEXITCODE -ne 0) { throw 'WinFsp import library creation failed.' }

$project = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$sqliteSrc = Join-Path $project 'third_party\sqlite\sqlite3.c'
$sqliteHdr = Join-Path $project 'third_party\sqlite\sqlite3.h'
$sqliteObj = Join-Path $buildPath 'sqlite3.o'
$sqliteStamp = Join-Path $buildPath 'sqlite3.stamp'
$stampValue = 'mingw-x64|' + (& gcc --version | Select-Object -First 1) + '|' + (Get-Item $sqliteSrc).LastWriteTimeUtc.Ticks + '|' + (Get-Item $sqliteHdr).LastWriteTimeUtc.Ticks
if (-not (Test-Path -LiteralPath $sqliteObj) -or -not (Test-Path -LiteralPath $sqliteStamp) -or ((Get-Content -Raw $sqliteStamp) -ne $stampValue)) {
    & gcc -O2 -w -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS5 -c $sqliteSrc -o $sqliteObj
    if ($LASTEXITCODE -ne 0) { throw 'SQLite compilation failed.' }
    Set-Content -NoNewline -LiteralPath $sqliteStamp -Value $stampValue
}

$coreSources = @(
    (Join-Path $project 'src\core\sha256.cpp'),
    (Join-Path $project 'src\core\diff_engine.cpp'),
    (Join-Path $project 'src\core\sqlite_workspace.cpp')
)

& g++ -std=c++20 -O2 -Wall -Wextra -Werror -DNOMINMAX -municode -isystem $includePath (Join-Path $PSScriptRoot 'mount.cpp') @coreSources $sqliteObj $library -ladvapi32 -o $executable
if ($LASTEXITCODE -ne 0) { throw 'Mount build failed.' }
Get-Item -LiteralPath $executable
