param(
    [Parameter(Mandatory = $true)]
    [string]$GamePath
)

$ErrorActionPreference = 'Stop'
$target = Join-Path $GamePath 'gow3_pc\out\gow3-probe.exe'

if (Get-Process -Name 'gow3-probe' -ErrorAction SilentlyContinue) {
    throw 'Close the game before applying the compatibility update.'
}
if (-not (Test-Path -LiteralPath $target)) {
    throw "Executable not found: $target"
}

function Find-BytePattern {
    param([byte[]]$Bytes, [byte[]]$Pattern)
    $offsets = [System.Collections.Generic.List[int]]::new()
    for ($offset = 0; $offset -le $Bytes.Length - $Pattern.Length; $offset++) {
        $matches = $true
        for ($index = 0; $index -lt $Pattern.Length; $index++) {
            if ($Bytes[$offset + $index] -ne $Pattern[$index]) { $matches = $false; break }
        }
        if ($matches) { $offsets.Add($offset) }
    }
    return $offsets
}

$original = [byte[]](0x48, 0x85, 0xC0, 0x0F, 0x84, 0x6F, 0x02, 0x00, 0x00, 0x80, 0x38, 0x30, 0x0F, 0x95, 0xC0)
$patched  = [byte[]](0x31, 0xC0, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90)
$marker   = [Text.Encoding]::ASCII.GetBytes('GOW3_VOL_REPEATS')
$bytes = [System.IO.File]::ReadAllBytes($target)

if ((Find-BytePattern $bytes $marker).Count -eq 0) {
    throw 'This executable does not contain the compatible volumetric-light implementation. No changes were made.'
}
if ((Find-BytePattern $bytes $patched).Count -eq 1) {
    Write-Host 'The crash compatibility update is already applied.' -ForegroundColor Green
    exit 0
}

$offsets = Find-BytePattern $bytes $original
if ($offsets.Count -ne 1) {
    throw "Could not identify the safe patch point (matches: $($offsets.Count)). No changes were made."
}

$backupDirectory = Join-Path (Split-Path -Parent $target) '.volumetric-crash-fix-backups'
New-Item -ItemType Directory -Path $backupDirectory -Force | Out-Null
$backup = Join-Path $backupDirectory ("gow3-probe.exe.before-volumetric-crash-fix-{0}.bak" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
[System.IO.File]::Copy($target, $backup, $false)
[Array]::Copy($patched, 0, $bytes, $offsets[0], $patched.Length)
[System.IO.File]::WriteAllBytes($target, $bytes)

Write-Host 'Crash compatibility update applied.' -ForegroundColor Green
Write-Host "Backup: $backup"
