$ErrorActionPreference = 'Stop'
$ServiceName = 'fughetta-service-default'

$existing = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
if (-not $existing) {
    exit 0
}

if ($existing.Status -ne 'Stopped') {
    & sc.exe stop $ServiceName | Out-Null
    $deadline = (Get-Date).AddSeconds(25)
    while ((Get-Date) -lt $deadline) {
        $existing.Refresh()
        if ($existing.Status -eq 'Stopped') { break }
        Start-Sleep -Milliseconds 250
    }
}

& sc.exe delete $ServiceName | Out-Null
if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 1060 -and $LASTEXITCODE -ne 1072) {
    throw "sc.exe delete failed with exit code $LASTEXITCODE"
}
