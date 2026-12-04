#Requires -Version 7
# Builds the Windows launcher from the current commit and packs it with the documentation into
# build/launcher/tox2recomp-launcher-<hash>.zip.
#
# The launcher clones the commit it was built from, so that commit must already be on the remote,
# and the packaged files must match it: the script refuses uncommitted changes in them.
[CmdletBinding()]
param(
    # Repository the launcher clones. Default: the URL of the remote "origin".
    [string]$SourceRepo,
    # Version string printed by --version. Default: dev-<hash>.
    [string]$Version,
    # Skip the check that the commit exists on the remote, for a local test build.
    [switch]$AllowUnpushed
)

$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).ProviderPath
$launcherDir = Join-Path $repoRoot 'tools/launcher'

function Invoke-Git {
    $out = & git -C $repoRoot @args
    if ($LASTEXITCODE -ne 0) { throw "git $($args -join ' ') failed" }
    $out
}

# Files that go into the archive, as paths relative to the repository root. The repository-level
# files keep their place, so the links between them still work inside the archive.
$docFiles = @('README.md', 'LICENSE', 'THIRD_PARTY_NOTICES.md', 'tools/launcher/README.md')
$docDirs = @('docs')

$dirty = Invoke-Git status --porcelain -- tools/launcher @docFiles @docDirs
if ($dirty) {
    throw "Uncommitted changes in the packaged files; commit them first:`n$($dirty -join "`n")"
}

$commit = Invoke-Git rev-parse HEAD
$short = Invoke-Git rev-parse --short=7 HEAD

if (-not $SourceRepo) {
    $SourceRepo = Invoke-Git remote get-url origin
}
if ($SourceRepo -notmatch '^https://') {
    throw "The launcher clones over HTTPS; pass -SourceRepo https://... (got '$SourceRepo')"
}
if (-not $AllowUnpushed) {
    # A player's launcher can only fetch a commit that the remote has.
    Invoke-Git fetch --quiet origin | Out-Null
    $remoteBranches = Invoke-Git branch --remotes --contains $commit
    if (-not $remoteBranches) {
        throw "Commit $short is not on the remote; push it first (or pass -AllowUnpushed for a local test)."
    }
}
if (-not $Version) {
    $Version = "dev-$short"
}

$outDir = Join-Path $repoRoot 'build/launcher'
$name = "tox2recomp-launcher-$short"
$stage = Join-Path $outDir $name
$zip = Join-Path $outDir "$name.zip"
if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
[void][System.IO.Directory]::CreateDirectory($stage)

$ldflags = "-X main.version=$Version -X main.sourceCommit=$commit -X main.sourceRepo=$SourceRepo"
Push-Location $launcherDir
try {
    $env:CGO_ENABLED = '0'
    $env:GOOS = 'windows'
    $env:GOARCH = 'amd64'
    & go build -trimpath -ldflags $ldflags -o (Join-Path $stage 'tox2-launcher.exe') .
    if ($LASTEXITCODE -ne 0) { throw 'go build failed' }
}
finally {
    Remove-Item Env:CGO_ENABLED, Env:GOOS, Env:GOARCH -ErrorAction SilentlyContinue
    Pop-Location
}

# The launcher's own notices (its Go dependencies) sit next to the exe; the repository's notices
# keep their name and place.
Copy-Item -LiteralPath (Join-Path $launcherDir 'THIRD_PARTY_NOTICES.txt') -Destination $stage
foreach ($file in $docFiles) {
    $dest = Join-Path $stage $file
    [void][System.IO.Directory]::CreateDirectory((Split-Path -Parent $dest))
    Copy-Item -LiteralPath (Join-Path $repoRoot $file) -Destination $dest
}
foreach ($dir in $docDirs) {
    Copy-Item -LiteralPath (Join-Path $repoRoot $dir) -Destination (Join-Path $stage $dir) -Recurse
}

# The archive holds one top-level folder, so extracting it does not spread files.
Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::CreateFromDirectory($stage, $zip,
    [System.IO.Compression.CompressionLevel]::Optimal, $true)
Remove-Item -LiteralPath $stage -Recurse -Force

$hash = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
"launcher: $zip"
"sha256: $hash"
