param(
    [Parameter(Mandatory = $true)]
    [string]$LauncherExe,
    [Parameter(Mandatory = $true)]
    [string]$OutputDirectory,
    [Parameter(Mandatory = $true)]
    [ValidatePattern('^[0-9]+\.[0-9]+\.[0-9]+(?:-[A-Za-z0-9.-]+)?$')]
    [string]$Version
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$launcher = (Resolve-Path -LiteralPath $LauncherExe).Path
if ((Split-Path -Leaf $launcher) -ne 'TxKLauncher.exe') {
    throw 'Choose the Release build of TxKLauncher.exe.'
}

$files = [ordered]@{
    'TxKLauncher.exe' = $launcher
    'TxKLauncher.halo.dds' = (Join-Path $PSScriptRoot 'TxKLauncher.halo.dds')
    'README.md' = (Join-Path $root 'README.md')
    'docs/title-screen.png' = (Join-Path $root 'docs/title-screen.png')
    'THIRD-PARTY-NOTICES.md' = (Join-Path $root 'THIRD-PARTY-NOTICES.md')
    'licenses/OpenXR-LICENSE.txt' = (Join-Path $root 'licenses/OpenXR-LICENSE.txt')
    'licenses/OpenXR-MIT.txt' = (Join-Path $root 'licenses/OpenXR-MIT.txt')
    'licenses/JsonCpp-LICENSE.txt' = (Join-Path $root 'licenses/JsonCpp-LICENSE.txt')
}
foreach ($file in $files.Values) {
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) {
        throw "Release file missing: $file"
    }
}

New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
$destination = (Resolve-Path -LiteralPath $OutputDirectory).Path
$archive = Join-Path $destination "TxKLauncher-$Version-Windows-x64.zip"
$temporary = Join-Path $destination ("TxKLauncher-" + [guid]::NewGuid().ToString('N') + '.tmp')
Add-Type -AssemblyName System.IO.Compression.FileSystem
try {
    $zip = [IO.Compression.ZipFile]::Open($temporary, [IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($entry in $files.GetEnumerator()) {
            [IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $zip, $entry.Value, $entry.Key, [IO.Compression.CompressionLevel]::Optimal
            ) | Out-Null
        }
    } finally {
        $zip.Dispose()
    }
    Move-Item -LiteralPath $temporary -Destination $archive -Force
} finally {
    if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary }
}
Get-Item -LiteralPath $archive
