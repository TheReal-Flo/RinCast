<#
  Checks that the version in VERSION can be released (its tag is new, CHANGELOG.md has a dated
  section for it) and writes that section, without its heading, to -OutFile as the release notes.

      pwsh scripts/release-notes.ps1 -OutFile notes.md
#>
param([Parameter(Mandatory)][string]$OutFile)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent

$version = (Get-Content (Join-Path $root 'VERSION') -TotalCount 1).Trim()
if ($version -notmatch '^\d+\.\d+\.\d+$') { throw "VERSION must be major.minor.patch, got '$version'" }
$found = git -C $root ls-remote --tags origin "refs/tags/v$version"
if ($LASTEXITCODE -ne 0) { throw 'Reading the tags from origin failed.' }
if ($found) { throw "v$version already exists. Raise the version in VERSION first." }

$lines = Get-Content (Join-Path $root 'CHANGELOG.md') -Encoding utf8
$start = -1
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match "^## $([regex]::Escape($version))(\s|$)") { $start = $i; break }
}
if ($start -lt 0) { throw "CHANGELOG.md has no '## $version' section." }
if ($lines[$start] -match 'unreleased') { throw "CHANGELOG.md still says '$($lines[$start])'. Put the release date in." }
$end = $lines.Count
for ($i = $start + 1; $i -lt $lines.Count; $i++) { if ($lines[$i] -match '^## ') { $end = $i; break } }
$notes = ($lines[($start + 1)..($end - 1)] -join "`n").Trim()
Set-Content $OutFile $notes -Encoding utf8
