#Requires -Version 7.0
$ErrorActionPreference = 'Stop'
$temporaryRoot = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$fixtureRoot = Join-Path $temporaryRoot ('cr-publisher-' + [Guid]::NewGuid().ToString('N'))
$previousToken = $env:GITEE_ACCESS_TOKEN
$global:crPublisherFixture = @{ release = $null; assets = @{}; corrupt = $false; writes = 0 }
$publisher = Join-Path $PSScriptRoot 'publish-gitee-release.ps1'

function Invoke-RestMethod {
    param($Uri, $Headers, $Method = 'Get', $ContentType, $Body, $Form, $TimeoutSec)
    if ($Headers.Authorization -ne 'Bearer fixture-only') { throw 'Invalid fixture authentication.' }
    if ($Uri -eq 'https://gitee.com/api/v5/repos/LoyDgIk/CloudRedirect') {
        return @{ permission = @{ push = $true } }
    }
    if ($Uri -eq 'https://gitee.com/api/v5/repos/LoyDgIk/CloudRedirect/releases' -and $Method -eq 'Post') {
        $payload = [Text.Encoding]::UTF8.GetString($Body) | ConvertFrom-Json
        if ($payload.tag_name -ne 'v2.6.10' -or $payload.target_commitish -ne (git rev-parse HEAD)) { throw 'Wrong release commit.' }
        $global:crPublisherFixture.release = @{ id = 42 }
        ++$global:crPublisherFixture.writes
        return $global:crPublisherFixture.release
    }
    if ($Uri -eq 'https://gitee.com/api/v5/repos/LoyDgIk/CloudRedirect/releases/42/attach_files?per_page=100&page=1') {
        return ,@($global:crPublisherFixture.assets.Values)
    }
    if ($Uri -eq 'https://gitee.com/api/v5/repos/LoyDgIk/CloudRedirect/releases/42/attach_files' -and $Method -eq 'Post') {
        $asset = @{ name = $Form.file.Name; size = $Form.file.Length; browser_download_url = "https://gitee.com/fixture/$($Form.file.Name)"; bytes = [IO.File]::ReadAllBytes($Form.file.FullName) }
        $global:crPublisherFixture.assets[$asset.name] = $asset
        ++$global:crPublisherFixture.writes
        return $asset
    }
    throw "Unexpected fixture request: $Method $Uri"
}

function Invoke-WebRequest {
    param($Uri, $Headers, [switch]$SkipHttpErrorCheck, $TimeoutSec, $OutFile)
    if ($Uri -eq 'https://gitee.com/api/v5/repos/LoyDgIk/CloudRedirect/releases/tags/v2.6.10') {
        return @{ StatusCode = 200; Content = $(if ($global:crPublisherFixture.release) { '{"id":42}' } else { 'null' }) }
    }
    if ($OutFile -and $Uri.StartsWith('https://gitee.com/fixture/')) {
        $name = $Uri.Split('/')[-1]
        $bytes = [byte[]]$global:crPublisherFixture.assets[$name].bytes.Clone()
        if ($global:crPublisherFixture.corrupt -and $name -eq 'cloud_redirect.dll') { $bytes[0] = 0 }
        [IO.File]::WriteAllBytes($OutFile, $bytes)
        return
    }
    throw "Unexpected fixture download: $Uri"
}

function Assert-Rejected([scriptblock]$Action, [string]$Pattern) {
    try { & $Action; throw 'Expected rejection.' }
    catch { if ($_.Exception.Message -notlike $Pattern) { throw } }
}

try {
    New-Item -ItemType Directory -Path $fixtureRoot | Out-Null
    Push-Location -LiteralPath $fixtureRoot
    try {
        git init -b master | Out-Null
        git config user.name 'Publisher fixture'
        git config user.email 'fixture@example.invalid'
        git config core.hooksPath (Join-Path $fixtureRoot 'empty-hooks')
        Set-Content -LiteralPath notes.md -Value 'Core DLL release' -Encoding utf8
        git add notes.md
        git commit -m fixture | Out-Null
        git tag -a v2.6.10 -m fixture
        $redirect = 'file:///' + $fixtureRoot.Replace('\', '/')
        git config "url.$redirect.insteadOf" 'https://gitee.com/LoyDgIk/CloudRedirect.git'
        if ($LASTEXITCODE -ne 0) { throw 'Could not configure fixture repository.' }
        [IO.File]::WriteAllBytes((Join-Path $fixtureRoot 'cloud_redirect.dll'), [byte[]]@(77, 90, 1, 2))
        $digest = (Get-FileHash cloud_redirect.dll).Hash.ToLowerInvariant()
        Set-Content -LiteralPath cloud_redirect.dll.sha256 -Value "$digest  cloud_redirect.dll" -Encoding ascii
        $env:GITEE_ACCESS_TOKEN = 'fixture-only'
        $arguments = @{ Tag = 'v2.6.10'; NotesPath = 'notes.md'; Files = @('cloud_redirect.dll', 'cloud_redirect.dll.sha256') }
        & $publisher @arguments | Out-Null
        if ($global:crPublisherFixture.writes -ne 3) { throw 'Creation must create one release and two assets.' }
        & $publisher @arguments | Out-Null
        if ($global:crPublisherFixture.writes -ne 3) { throw 'Resume must not overwrite published assets.' }
        $global:crPublisherFixture.corrupt = $true
        Assert-Rejected { & $publisher @arguments | Out-Null } 'Published attachment content differs*'
        Set-Content -LiteralPath cloud_redirect.dll.sha256 -Value 'incorrect' -Encoding ascii
        Assert-Rejected { & $publisher @arguments | Out-Null } 'DLL checksum does not match*'
        if ($global:crPublisherFixture.writes -ne 3) { throw 'Rejected publication must not mutate assets.' }
        Write-Output 'PASS: HTTPS Git authentication with local URL redirect; release creation/resume/readback hashes, same-size corruption and checksum rejection. No external writes.'
    } finally { Pop-Location }
} finally {
    $env:GITEE_ACCESS_TOKEN = $previousToken
    Remove-Variable -Name crPublisherFixture -Scope Global
    $resolved = [IO.Path]::GetFullPath($fixtureRoot)
    if (!$resolved.StartsWith($temporaryRoot, [StringComparison]::OrdinalIgnoreCase)) { throw 'Fixture directory escaped the temporary root.' }
    if (Test-Path -LiteralPath $resolved) { Remove-Item -LiteralPath $resolved -Recurse -Force }
}
