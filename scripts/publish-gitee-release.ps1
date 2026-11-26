#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Tag,
    [Parameter(Mandatory)][string]$NotesPath,
    [Parameter(Mandatory)][string[]]$Files,
    [string]$Repository = 'LoyDgIk/CloudRedirect',
    [string]$CredentialRepository = 'LoyDgIk/FlSteamLua',
    [string]$Name,
    [switch]$Prerelease
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'gitee-auth.ps1')
if ($Repository -notmatch '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$') { throw 'Repository must be owner/repository.' }
if (!$Name) { $Name = "$($Repository.Split('/')[-1]) $Tag" }
$notes = Get-Content -LiteralPath $NotesPath -Raw -Encoding utf8
if ([string]::IsNullOrWhiteSpace($notes)) { throw 'Release notes are empty.' }
$artifacts = @($Files | ForEach-Object { Get-Item -Path $_ -ErrorAction Stop })
if (!$artifacts -or @($artifacts | Where-Object { $_.PSIsContainer }).Count) {
    throw 'Files must identify release artifacts.'
}
if (@($artifacts.Name | Select-Object -Unique).Count -ne $artifacts.Count) {
    throw 'Release artifact names must be unique.'
}
if ((@($artifacts.Name | Sort-Object) -join ',') -ne 'cloud_redirect.dll,cloud_redirect.dll.sha256') {
    throw 'CloudRedirect releases contain only cloud_redirect.dll and cloud_redirect.dll.sha256.'
}
$dll = $artifacts | Where-Object Name -eq 'cloud_redirect.dll'
$checksum = $artifacts | Where-Object Name -eq 'cloud_redirect.dll.sha256'
$expected = (Get-FileHash -LiteralPath $dll.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
if ((Get-Content -LiteralPath $checksum.FullName -Raw -Encoding utf8).Trim() -ne "$expected  cloud_redirect.dll") {
    throw 'DLL checksum does not match the release artifact.'
}
$base = "https://gitee.com/api/v5/repos/$Repository"
$headers = Get-GiteePublishHeaders -Repository $Repository -CredentialRepository $CredentialRepository
Test-GiteePublishAccess -Repository $Repository -Headers $headers
$encodedTag = [Uri]::EscapeDataString($Tag)
# The tag must already be present on Gitee; publishing never creates a tag at an unrelated HEAD.
git check-ref-format "refs/tags/$Tag"
if ($LASTEXITCODE -ne 0) { throw 'Invalid release tag.' }
$refOutput = Invoke-GiteeGit -Repository $Repository -CredentialRepository $CredentialRepository -Arguments @('ls-remote', '--exit-code', "https://gitee.com/$Repository.git", "refs/tags/$Tag", "refs/tags/$Tag^{}")
$refs = @($refOutput.Trim() -split '\r?\n' | Where-Object { $_ })
if (!$refs) { throw 'Push the release tag to Gitee before publishing.' }
$commitish = ($refs[-1] -split '\s+')[0]
$localCommit = git rev-parse "$Tag^{commit}"
if ($LASTEXITCODE -ne 0 -or $localCommit -ne $commitish) { throw 'Remote tag does not match the local release commit.' }
$response = Invoke-WebRequest -Uri "$base/releases/tags/$encodedTag" -Headers $headers -SkipHttpErrorCheck -TimeoutSec 30
$release = $null
if ($response.StatusCode -eq 200) {
    $release = $response.Content | ConvertFrom-Json
} elseif ($response.StatusCode -ne 404) {
    throw "Cannot check Gitee release: HTTP $($response.StatusCode)"
}
# Gitee returns HTTP 200 with JSON null for an existing tag without a release.
if (!$release) {
    $body = @{
        tag_name = $Tag
        target_commitish = $commitish
        name = $Name
        body = $notes
        prerelease = [bool]$Prerelease
    } | ConvertTo-Json
    $release = Invoke-RestMethod -Method Post -Uri "$base/releases" -Headers $headers -ContentType 'application/json; charset=utf-8' -Body ([Text.Encoding]::UTF8.GetBytes($body)) -TimeoutSec 30
}
if (!$release.id) { throw 'Gitee returned a release without an ID.' }
$existing = @()
$page = 1
do {
    $batch = Invoke-RestMethod -Uri "$base/releases/$($release.id)/attach_files?per_page=100&page=$page" -Headers $headers -TimeoutSec 30
    $existing += $batch
    $page++
} while ($batch.Count -eq 100)
foreach ($file in $artifacts) {
    $published = @($existing | Where-Object { $_.name -eq $file.Name })
    if ($published.Count) {
        if ($published.Count -ne 1 -or $published[0].size -ne $file.Length) {
            throw "Published attachment differs from the local file: $($file.Name). Use a new version."
        }
        Write-Output "Already published: $($file.Name)"
        continue
    }
    $uploaded = Invoke-RestMethod -Method Post -Uri "$base/releases/$($release.id)/attach_files" -Headers $headers -Form @{ file = $file } -TimeoutSec 600
    if ($uploaded.name -ne $file.Name -or $uploaded.size -ne $file.Length) {
        throw "Gitee returned unexpected attachment metadata for $($file.Name)."
    }
    Write-Output "Published: $($file.Name)"
}
$attachments = Invoke-RestMethod -Uri "$base/releases/$($release.id)/attach_files?per_page=100&page=1" -Headers $headers -TimeoutSec 30
if ((($attachments.name | Sort-Object) -join ',') -ne 'cloud_redirect.dll,cloud_redirect.dll.sha256') {
    throw 'Published release attachment set is not the core DLL and checksum pair.'
}
$verifyDirectory = Join-Path ([IO.Path]::GetTempPath()) ('cr-release-verify-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $verifyDirectory | Out-Null
try {
    foreach ($file in $artifacts) {
        $asset = @($attachments | Where-Object name -eq $file.Name)
        if ($asset.Count -ne 1) { throw "Missing or duplicated release attachment: $($file.Name)" }
        $download = Join-Path $verifyDirectory $file.Name
        Invoke-WebRequest -Uri $asset[0].browser_download_url -OutFile $download -TimeoutSec 120 | Out-Null
        if ((Get-FileHash -LiteralPath $download -Algorithm SHA256).Hash -ne (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash) {
            throw "Published attachment content differs: $($file.Name). Existing assets were not overwritten."
        }
        Write-Output "Verified: $($file.Name)"
    }
} finally {
    # The directory is created locally and contains only the two fixed names.
    foreach ($name in @('cloud_redirect.dll', 'cloud_redirect.dll.sha256')) {
        $temporary = Join-Path $verifyDirectory $name
        if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary }
    }
    Remove-Item -LiteralPath $verifyDirectory
}
Write-Output "https://gitee.com/$Repository/releases/tag/$encodedTag"
