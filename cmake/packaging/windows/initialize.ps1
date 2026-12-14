param(
    [Parameter(Mandatory = $true)][string]$Prefix,
    [Parameter(Mandatory = $true)][string]$Workspace
)
$ErrorActionPreference = 'Stop'
$Prefix = [System.IO.Path]::GetFullPath($Prefix)
$ServiceName = 'fughetta-service-default'

[System.IO.Directory]::CreateDirectory($Workspace) | Out-Null
$acl = New-Object System.Security.AccessControl.DirectorySecurity
$acl.SetAccessRuleProtection($true, $false)
foreach ($sid in @('S-1-5-18', 'S-1-5-32-544', 'S-1-5-19')) {
    $identity = New-Object System.Security.Principal.SecurityIdentifier($sid)
    $rule = New-Object System.Security.AccessControl.FileSystemAccessRule(
        $identity, 'FullControl', 'ContainerInherit,ObjectInherit', 'None', 'Allow')
    $acl.AddAccessRule($rule)
}
Set-Acl -LiteralPath $Workspace -AclObject $acl
foreach ($name in @('state', 'logs')) {
    [System.IO.Directory]::CreateDirectory((Join-Path $Workspace $name)) | Out-Null
}
$config = Join-Path $Workspace 'config.json'
if (-not (Test-Path -LiteralPath $config)) {
    $template = Get-Content -Raw -LiteralPath (Join-Path $Prefix 'share/fughetta-service/config.json.in')
    $installPath = ($Prefix.TrimEnd('\').Replace('\', '/') | ConvertTo-Json -Compress).Trim('"')
    $statePath = ((Join-Path $Workspace 'state').Replace('\', '/') | ConvertTo-Json -Compress).Trim('"')
    $text = $template.Replace('@PREFIX@', $installPath).Replace('@STATE@', $statePath).Replace('@EXE@', '.exe')
    [System.IO.File]::WriteAllText($config, $text, (New-Object System.Text.UTF8Encoding($false)))
}

$exe = Join-Path $Prefix 'bin\fughetta-service.exe'
$logs = Join-Path $Workspace 'logs'
$binPath = "`"$exe`" --service --instance default --log-dir `"$logs`" `"$config`""

$existing = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
if ($existing) {
    if ($existing.Status -ne 'Stopped') {
        & sc.exe stop $ServiceName | Out-Null
        $deadline = (Get-Date).AddSeconds(25)
        while ((Get-Date) -lt $deadline) {
            $existing.Refresh()
            if ($existing.Status -eq 'Stopped') { break }
            Start-Sleep -Milliseconds 250
        }
    }
    & sc.exe config $ServiceName binPath= $binPath start= auto obj= "NT AUTHORITY\LocalService" DisplayName= "Fughetta (default workspace)" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "sc.exe config failed with exit code $LASTEXITCODE" }
} else {
    & sc.exe create $ServiceName binPath= $binPath start= auto obj= "NT AUTHORITY\LocalService" DisplayName= "Fughetta (default workspace)" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "sc.exe create failed with exit code $LASTEXITCODE" }
}

& sc.exe description $ServiceName "Fughetta workspace source, semantic analysis, and build service" | Out-Null
& sc.exe failure $ServiceName reset= 86400 actions= restart/5000/restart/5000/restart/5000 | Out-Null
if ($LASTEXITCODE -ne 0) { throw "sc.exe failure failed with exit code $LASTEXITCODE" }

& sc.exe start $ServiceName | Out-Null
if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 1056) {
    throw "sc.exe start failed with exit code $LASTEXITCODE"
}
