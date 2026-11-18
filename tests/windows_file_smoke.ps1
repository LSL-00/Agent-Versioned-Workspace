param(
    [Parameter(Mandatory)]
    [string] $Root
)

$ErrorActionPreference = 'Stop'
$rootDirectory = Get-Item -LiteralPath $Root
if (-not $rootDirectory.PSIsContainer -or $rootDirectory.PSProvider.Name -ne 'FileSystem') {
    throw 'Root must be an existing filesystem directory.'
}

$testDir = Join-Path $rootDirectory.FullName ('proj62-smoke-' + [guid]::NewGuid())
[IO.Directory]::CreateDirectory($testDir) | Out-Null
$original = Join-Path $testDir 'original.bin'
$renamed = Join-Path $testDir 'renamed.bin'
try {
    $bytes = [Text.Encoding]::ASCII.GetBytes('ABCD')
    [IO.File]::WriteAllBytes($original, $bytes)
    $file = [IO.File]::OpenRead($original)
    try {
        $file.Position = 1
        $buffer = [byte[]]::new(2)
        if ($file.Read($buffer, 0, 2) -ne 2 -or
            [Text.Encoding]::ASCII.GetString($buffer) -cne 'BC') {
            throw 'Offset read did not return BC.'
        }
    }
    finally {
        $file.Dispose()
    }
    [IO.File]::Move($original, $renamed)
    if ([IO.File]::Exists($original) -or
        [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($renamed)) -cne 'ABCD') {
        throw 'Rename did not preserve the file.'
    }
    [IO.File]::Delete($renamed)
    if ([IO.File]::Exists($renamed)) {
        throw 'The renamed file still exists after delete.'
    }
    "PASS: write ABCD; read BC at offset 1; rename; delete. Root: $($rootDirectory.FullName)"
}
finally {
    [IO.File]::Delete($original)
    [IO.File]::Delete($renamed)
    [IO.Directory]::Delete($testDir)
}
