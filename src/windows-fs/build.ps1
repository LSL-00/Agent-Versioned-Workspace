param(
    [string] $IncludeDirectory = (Join-Path ${env:ProgramFiles(x86)} 'WinFsp\inc'),
    [string] $OutputDirectory = (Join-Path $PSScriptRoot '..\..\build\windows-fs')
)

$ErrorActionPreference = 'Stop'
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
& g++ -std=c++20 -Wall -Wextra -Werror -municode -isystem $includePath (Join-Path $PSScriptRoot 'mount.cpp') $library -ladvapi32 -o $executable
if ($LASTEXITCODE -ne 0) { throw 'Mount build failed.' }
Get-Item -LiteralPath $executable
