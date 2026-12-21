#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Region16,
    [Parameter(Mandatory)][string]$FixtureRoot
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if (-not $IsWindows) { throw 'This test requires Windows file-sharing semantics.' }

$exe = Get-Item -LiteralPath $Region16
$base = Get-Item -LiteralPath $FixtureRoot
if ($exe.PSIsContainer -or $exe.Extension -ne '.exe' -or -not $base.PSIsContainer) {
    throw 'Supply an existing region16.exe and a writable disposable fixture directory.'
}
$path = Join-Path $base.FullName ('region16-held-manifest-' + [guid]::NewGuid().ToString('N'))
$fixture = New-Item -ItemType Directory -Path $path
$manifest = Join-Path $fixture.FullName 'held.region'
$id = '941825'
$offset = '8388607' # One byte in each of segments 0 and 1.

function Invoke-Region16([string[]]$Arguments, [string]$ExpectedOut, [string]$ExpectedError = '') {
    $start = [Diagnostics.ProcessStartInfo]::new($exe.FullName)
    $start.WorkingDirectory = $fixture.FullName
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    foreach ($word in $Arguments) { $start.ArgumentList.Add($word) }
    $child = [Diagnostics.Process]::Start($start)
    try {
        $stdout = $child.StandardOutput.ReadToEndAsync()
        $stderr = $child.StandardError.ReadToEndAsync()
        if (-not $child.WaitForExit(15000)) {
            $child.Kill()
            $null = $child.WaitForExit(5000)
            throw "region16 $($Arguments[0]) timed out."
        }
        $outText = $stdout.GetAwaiter().GetResult().TrimEnd()
        $errText = $stderr.GetAwaiter().GetResult().TrimEnd()
        $expectedExit = if ($ExpectedError -eq '') { 0 } else { 1 }
        if ($child.ExitCode -ne $expectedExit -or $outText -cne $ExpectedOut -or
            $errText -cne $ExpectedError) {
            throw "Unexpected region16 $($Arguments[0]): exit=$($child.ExitCode), stdout=[$outText], stderr=[$errText]."
        }
    } finally {
        $child.Dispose()
    }
}

function Get-FixtureInventory {
    foreach ($file in Get-ChildItem -LiteralPath $fixture.FullName -Force | Sort-Object Name) {
        if ($file.PSIsContainer) { throw "Unexpected directory: $($file.Name)" }
        $hash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
        '{0}:{1}' -f $file.Name, $hash
    }
}

Invoke-Region16 -Arguments @('create', $manifest, $id) -ExpectedOut "created id=$id logical_bytes=17179869184 segment_bytes=8388608"
Invoke-Region16 -Arguments @('set', $manifest, $id, $offset, 'aabb') -ExpectedOut 'wrote_bytes=2'
Invoke-Region16 -Arguments @('read', $manifest, $id, $offset, '2') -ExpectedOut 'aabb'
$before = @(Get-FixtureInventory)
if ($before.Count -ne 3) { throw "Expected just one manifest and two initial packs, got $($before.Count) entries." }

# Matches region16's own regular snapshot reader: read access, allow reads,
# prohibit delete/rename. The old data should remain readable through another
# process even after the writer reached and failed the manifest install.
$hold = [IO.File]::Open($manifest, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
try {
    Invoke-Region16 -Arguments @('set', $manifest, $id, $offset, 'ccdd') -ExpectedOut '' `
        -ExpectedError 'region16: snapshot install failed (already exists, sharing, or volume failure)'
    Invoke-Region16 -Arguments @('read', $manifest, $id, $offset, '2') -ExpectedOut 'aabb'
    $afterFailure = @(Get-FixtureInventory)
    if (($before -join "`n") -cne ($afterFailure -join "`n")) {
        throw "Failed manifest install altered committed bytes or left newly staged files: $($afterFailure -join ', ')"
    }
} finally {
    $hold.Dispose()
}

Invoke-Region16 -Arguments @('set', $manifest, $id, $offset, 'ccdd') -ExpectedOut 'wrote_bytes=2'
Invoke-Region16 -Arguments @('read', $manifest, $id, $offset, '2') -ExpectedOut 'ccdd'
$afterRetry = @(Get-FixtureInventory)
if ($afterRetry.Count -ne 5 -or
    -not (Test-Path -LiteralPath "$manifest.seg0.gen2" -PathType Leaf) -or
    -not (Test-Path -LiteralPath "$manifest.seg1.gen2" -PathType Leaf)) {
    throw "Retry did not cleanly commit both generation-2 packs: $($afterRetry -join ', ')"
}
Write-Output "PASS: held manifest denied publication, preserved old bytes and all original files, then released-handle retry committed both packs. Fixture: $path"