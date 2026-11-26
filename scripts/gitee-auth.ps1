#Requires -Version 7.0

function Get-GiteeCredentialPath {
    param([string]$Repository)
    if ($Repository -notmatch '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$') {
        throw 'Repository must be owner/repository.'
    }
    Join-Path $env:LOCALAPPDATA "FlSteamLua/publishing/$($Repository.Replace('/', '-')).credential.xml"
}

function Get-GiteePublishHeaders {
    param(
        [string]$Repository = 'LoyDgIk/CloudRedirect',
        [string]$CredentialRepository = 'LoyDgIk/FlSteamLua'
    )
    $token = $env:GITEE_ACCESS_TOKEN
    if (!$token) {
        $path = Get-GiteeCredentialPath -Repository $CredentialRepository
        if (!(Test-Path -LiteralPath $path)) {
            throw 'Configure the shared FlSteamLua publishing credential, or set GITEE_ACCESS_TOKEN before publishing.'
        }
        $credential = Import-Clixml -LiteralPath $path
        if ($credential -isnot [PSCredential]) { throw 'Invalid saved Gitee credential.' }
        $token = $credential.GetNetworkCredential().Password
    }
    @{ Authorization = "Bearer $token"; Accept = 'application/json' }
}

function Test-GiteePublishAccess {
    param([string]$Repository, [hashtable]$Headers)
    $repo = Invoke-RestMethod -Uri "https://gitee.com/api/v5/repos/$Repository" -Headers $Headers -TimeoutSec 30
    if (!$repo.permission.push -and !$repo.permission.admin) {
        throw "The Gitee token has no write access to $Repository. Grant projects access to this repository."
    }
}

function Invoke-GiteeGit {
    param(
        [Parameter(Mandatory)][string[]]$Arguments,
        [string]$Repository = 'LoyDgIk/CloudRedirect',
        [string]$CredentialRepository = 'LoyDgIk/FlSteamLua',
        [int]$TimeoutSeconds = 120
    )
    $headers = Get-GiteePublishHeaders -Repository $Repository -CredentialRepository $CredentialRepository
    $token = $headers.Authorization.Substring('Bearer '.Length)
    $user = $Repository.Split('/')[0]
    $basic = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes("${user}:$token"))
    $start = [Diagnostics.ProcessStartInfo]::new((Get-Command git -CommandType Application | Select-Object -First 1).Source)
    $start.UseShellExecute = $false
    $start.WorkingDirectory = $PWD.ProviderPath
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    foreach ($argument in $Arguments) { $start.ArgumentList.Add($argument) }
    # Authentication is confined to the child environment; no credential is
    # written to Git config, the remote URL, command arguments, or a file.
    $start.Environment['GIT_CONFIG_COUNT'] = '2'
    $start.Environment['GIT_CONFIG_KEY_0'] = 'http.https://gitee.com/.extraheader'
    $start.Environment['GIT_CONFIG_VALUE_0'] = "Authorization: Basic $basic"
    $start.Environment['GIT_CONFIG_KEY_1'] = 'credential.helper'
    $start.Environment['GIT_CONFIG_VALUE_1'] = ''
    $start.Environment['GIT_TERMINAL_PROMPT'] = '0'
    $start.Environment['GCM_INTERACTIVE'] = 'never'
    foreach ($trace in @('GIT_TRACE', 'GIT_TRACE_CURL', 'GIT_CURL_VERBOSE')) { $start.Environment.Remove($trace) | Out-Null }
    $process = [Diagnostics.Process]::new()
    $process.StartInfo = $start
    try {
        if (!$process.Start()) { throw 'Could not start Git.' }
        $output = $process.StandardOutput.ReadToEndAsync()
        $errorOutput = $process.StandardError.ReadToEndAsync()
        if (!$process.WaitForExit($TimeoutSeconds * 1000)) {
            $process.Kill($true)
            $process.WaitForExit()
            throw 'Gitee Git command timed out.'
        }
        $diagnostics = $errorOutput.GetAwaiter().GetResult()
        if ($process.ExitCode -ne 0) {
            throw "Gitee Git command failed (exit $($process.ExitCode)): $diagnostics"
        }
        $output.GetAwaiter().GetResult()
    } finally { $process.Dispose() }
}
