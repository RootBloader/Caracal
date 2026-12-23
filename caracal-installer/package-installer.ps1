<#
.SYNOPSIS
    Builds CaracalSetup.exe: the installer binary with the install tree appended.

.DESCRIPTION
    Build-time tooling, not install-time. The thing being replaced is the script
    that ran on the user's machine during the install; a script that runs on the
    build machine to lay out a package is a different job and a reasonable one.

    Three stages:

      1. Stage. `cmake --install` with no --component writes every component's
         files, which is the whole tree. There is no component selection in the
         installer, so there is none here either.

      2. Zip. Per-entry deflate, which is what lets the installer decompress on
         every core at once. NSIS packed one solid LZMA stream and could only
         ever unpack it on one.

      3. Append. The zip goes on the end of the published exe, followed by a
         24-byte trailer: 8 bytes of magic, then the payload's offset and length
         as little-endian int64. PayloadArchive.Open reads it back.

    Sign the result AFTER this runs, never before: trailing data past the last
    PE section is inside the Authenticode hash, so appending to a signed file
    invalidates the signature. This is the same ordering NSIS required.
#>

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$BuildDir,
    [Parameter(Mandatory = $true)][string]$InstallerProject,
    [Parameter(Mandatory = $true)][string]$OutputExe,
    [Parameter(Mandatory = $true)][string]$Version,
    [string]$Configuration = 'Release',
    [string]$DotnetExe = 'dotnet'
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$stageDir   = Join-Path $BuildDir 'installer-stage'
$publishDir = Join-Path $BuildDir 'installer-publish'
$payloadZip = Join-Path $BuildDir 'installer-payload.zip'

function Write-Stage([string]$Message) {
    Write-Host "==> $Message" -ForegroundColor Cyan
}

# --- 1. Stage the install tree -------------------------------------------------

Write-Stage "Staging the install tree into $stageDir"

if (Test-Path $stageDir) { Remove-Item -LiteralPath $stageDir -Recurse -Force }
New-Item -ItemType Directory -Path $stageDir -Force | Out-Null

# No --component: every component, which is every file. The eight CPack
# components the old package let a user untick are gone.
& cmake --install $BuildDir --prefix $stageDir --config $Configuration
if ($LASTEXITCODE -ne 0) { throw "cmake --install failed with $LASTEXITCODE" }

# The installer stages a copy of itself at install time, so a CaracalSetup.exe
# left in the tree by an earlier package would be packed into the payload and
# then overwritten by the copy. Drop it rather than shipping a stale one.
Get-ChildItem -LiteralPath $stageDir -Filter 'CaracalSetup.exe' -Recurse -ErrorAction SilentlyContinue |
    Remove-Item -Force

$stagedFiles = @(Get-ChildItem -LiteralPath $stageDir -Recurse -File)
$stagedBytes = ($stagedFiles | Measure-Object -Property Length -Sum).Sum
Write-Host ("    {0} files, {1:N0} MB" -f $stagedFiles.Count, ($stagedBytes / 1MB))

if ($stagedFiles.Count -eq 0) { throw "Nothing was staged. Has the project been built?" }
if (-not (Test-Path (Join-Path $stageDir 'Caracal.exe'))) {
    throw "The staged tree has no Caracal.exe. The install rules did not run as expected."
}

# --- 2. Compress ---------------------------------------------------------------

Write-Stage "Compressing the payload"

if (Test-Path $payloadZip) { Remove-Item -LiteralPath $payloadZip -Force }

Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::CreateFromDirectory(
    $stageDir,
    $payloadZip,
    [System.IO.Compression.CompressionLevel]::Optimal,
    $false)   # no wrapper directory: entries are relative to the install root

$zipBytes = (Get-Item -LiteralPath $payloadZip).Length
Write-Host ("    {0:N0} MB compressed ({1:P0} of staged)" -f ($zipBytes / 1MB), ($zipBytes / $stagedBytes))

# --- 3. Publish the installer --------------------------------------------------

Write-Stage "Publishing the installer"

if (Test-Path $publishDir) { Remove-Item -LiteralPath $publishDir -Recurse -Force }

& $DotnetExe publish $InstallerProject `
    -c $Configuration `
    -r win-x64 `
    --self-contained true `
    "-p:Version=$Version" `
    "-p:InformationalVersion=$Version" `
    -o $publishDir
if ($LASTEXITCODE -ne 0) { throw "dotnet publish failed with $LASTEXITCODE" }

$publishedExe = Join-Path $publishDir 'CaracalSetup.exe'
if (-not (Test-Path $publishedExe)) {
    throw "dotnet publish did not produce CaracalSetup.exe in $publishDir"
}

$exeBytes = (Get-Item -LiteralPath $publishedExe).Length
Write-Host ("    installer {0:N0} MB" -f ($exeBytes / 1MB))

# --- 4. Append -----------------------------------------------------------------

Write-Stage "Attaching the payload"

$outputDir = Split-Path -Parent $OutputExe
if ($outputDir -and -not (Test-Path $outputDir)) {
    New-Item -ItemType Directory -Path $outputDir -Force | Out-Null
}

Copy-Item -LiteralPath $publishedExe -Destination $OutputExe -Force

$output = [System.IO.File]::Open($OutputExe, 'Open', 'ReadWrite')
try {
    $output.Seek(0, 'End') | Out-Null
    $payloadOffset = $output.Position

    $input = [System.IO.File]::OpenRead($payloadZip)
    try {
        $input.CopyTo($output, 1MB)
    } finally {
        $input.Dispose()
    }

    $payloadLength = $output.Position - $payloadOffset

    # Must match PayloadArchive.MagicBytes.
    $output.Write([System.Text.Encoding]::ASCII.GetBytes('CRCLPAY1'), 0, 8)
    $output.Write([System.BitConverter]::GetBytes([int64]$payloadOffset), 0, 8)
    $output.Write([System.BitConverter]::GetBytes([int64]$payloadLength), 0, 8)
} finally {
    $output.Dispose()
}

$finalBytes = (Get-Item -LiteralPath $OutputExe).Length

Write-Host ""
Write-Host ("Wrote {0}" -f $OutputExe) -ForegroundColor Green
# Kept to plain ASCII deliberately: Windows PowerShell 5.1 reads a .ps1 without a
# BOM as ANSI, so a UTF-8 em-dash here is a parse error rather than a typo.
Write-Host ("  {0:N0} MB total - {1:N0} MB installer + {2:N0} MB payload" -f `
    ($finalBytes / 1MB), ($exeBytes / 1MB), ($zipBytes / 1MB))
Write-Host ("  unpacks to {0:N0} MB across {1:N0} files" -f ($stagedBytes / 1MB), $stagedFiles.Count)
Write-Host ""
Write-Host "Sign this file now if it is going to be released; signing before the" -ForegroundColor Yellow
Write-Host "payload was attached would have been invalidated by the append." -ForegroundColor Yellow
