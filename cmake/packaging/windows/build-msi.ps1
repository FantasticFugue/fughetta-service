param(
    [Parameter(Mandatory = $true)][string]$StageDir,
    [Parameter(Mandatory = $true)][string]$Version,
    [Parameter(Mandatory = $true)][string]$OutputPath,
    [string]$ReleaseUrl = '',
    [string]$WingetOutDir = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if ($Version -notmatch '^([0-9]+)\.([0-9]+)\.([0-9]+)$') {
    throw "Version '$Version' must be X.Y.Z"
}
if ([int]$Matches[1] -gt 255 -or [int]$Matches[2] -gt 255 -or [int]$Matches[3] -gt 65535) {
    throw "Version '$Version' exceeds MSI 255.255.65535 limits"
}

$UpgradeCode = '{F48A1B5C-5779-4778-8621-53535EA18F5A}'
$PathComponentGuid = '{9B2D3E6A-2A74-4D0E-9D6E-6E8B3F4C92A1}'
$ProductCode = "{$([Guid]::NewGuid().ToString().ToUpperInvariant())}"
$PackageCode = "{$([Guid]::NewGuid().ToString().ToUpperInvariant())}"

$StageDir = [System.IO.Path]::GetFullPath($StageDir).TrimEnd('\', '/')
$OutputPath = [System.IO.Path]::GetFullPath($OutputPath)
$OutputDir = Split-Path -Parent $OutputPath
if ($OutputDir) {
    [System.IO.Directory]::CreateDirectory($OutputDir) | Out-Null
}
if (Test-Path -LiteralPath $OutputPath) {
    Remove-Item -LiteralPath $OutputPath -Force
}

$WorkDir = Join-Path ([System.IO.Path]::GetTempPath()) ("fughetta-msi-" + [Guid]::NewGuid().ToString('N'))
[System.IO.Directory]::CreateDirectory($WorkDir) | Out-Null

function New-DeterministicGuid {
    param([string]$Seed)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $bytes = $sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes("fughetta-msi:${UpgradeCode}:${Seed}"))
    } finally {
        $sha.Dispose()
    }
    $guidBytes = New-Object byte[] 16
    [Array]::Copy($bytes, 0, $guidBytes, 0, 16)
    $guidBytes[6] = ($guidBytes[6] -band 0x0F) -bor 0x50
    $guidBytes[8] = ($guidBytes[8] -band 0x3F) -bor 0x80
    return "{$([Guid]::new($guidBytes).ToString().ToUpperInvariant())}"
}

function Invoke-MsiSql {
    param(
        [Parameter(Mandatory = $true)]$Database,
        [Parameter(Mandatory = $true)][string]$Sql,
        $Record = $null
    )
    $view = $Database.OpenView($Sql)
    try {
        if ($null -ne $Record) {
            [void]$view.Execute($Record)
        } else {
            [void]$view.Execute()
        }
    } finally {
        [void]$view.Close()
        [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($view)
    }
}

function Set-ComProperty {
    param(
        [Parameter(Mandatory = $true)]$Target,
        [Parameter(Mandatory = $true)][string]$Name,
        [Parameter(Mandatory = $true)][object[]]$Arguments
    )
    [void]$Target.GetType().InvokeMember($Name, [System.Reflection.BindingFlags]::SetProperty, $null, $Target, $Arguments)
}

function Add-MsiRow {
    param(
        [Parameter(Mandatory = $true)]$Installer,
        [Parameter(Mandatory = $true)]$Database,
        [Parameter(Mandatory = $true)][string]$Table,
        [Parameter(Mandatory = $true)][string[]]$Columns,
        [Parameter(Mandatory = $true)][AllowNull()][object[]]$Values
    )
    $placeholders = ($Columns | ForEach-Object { '?' }) -join ', '
    $colList = ($Columns | ForEach-Object { "``$_``" }) -join ', '
    $sql = "INSERT INTO ``$Table`` ($colList) VALUES ($placeholders)"
    $rec = $Installer.CreateRecord($Values.Count)
    try {
        for ($i = 0; $i -lt $Values.Count; $i++) {
            $val = $Values[$i]
            if ($null -eq $val) {
                continue
            } elseif ($val -is [int] -or $val -is [long]) {
                Set-ComProperty $rec 'IntegerData' @(($i + 1), [int]$val)
            } else {
                Set-ComProperty $rec 'StringData' @(($i + 1), [string]$val)
            }
        }
        Invoke-MsiSql -Database $Database -Sql $sql -Record $rec
    } finally {
        [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($rec)
    }
}

$installer = $null
$db = $null
try {
    $installer = New-Object -ComObject WindowsInstaller.Installer
    $db = $installer.OpenDatabase($OutputPath, 3)

    Invoke-MsiSql $db 'CREATE TABLE `Property` (`Property` CHAR(72) NOT NULL, `Value` LONGCHAR NOT NULL PRIMARY KEY `Property`)'
    Invoke-MsiSql $db 'CREATE TABLE `Directory` (`Directory` CHAR(72) NOT NULL, `Directory_Parent` CHAR(72), `DefaultDir` LONGCHAR NOT NULL LOCALIZABLE PRIMARY KEY `Directory`)'
    Invoke-MsiSql $db 'CREATE TABLE `Feature` (`Feature` CHAR(38) NOT NULL, `Feature_Parent` CHAR(38), `Title` CHAR(64) LOCALIZABLE, `Description` CHAR(255) LOCALIZABLE, `Display` SHORT, `Level` SHORT NOT NULL, `Directory_` CHAR(72), `Attributes` SHORT NOT NULL PRIMARY KEY `Feature`)'
    Invoke-MsiSql $db 'CREATE TABLE `Component` (`Component` CHAR(72) NOT NULL, `ComponentId` CHAR(38), `Directory_` CHAR(72) NOT NULL, `Attributes` SHORT NOT NULL, `Condition` CHAR(255), `KeyPath` CHAR(72) PRIMARY KEY `Component`)'
    Invoke-MsiSql $db 'CREATE TABLE `FeatureComponents` (`Feature_` CHAR(38) NOT NULL, `Component_` CHAR(72) NOT NULL PRIMARY KEY `Feature_`, `Component_`)'
    Invoke-MsiSql $db 'CREATE TABLE `File` (`File` CHAR(72) NOT NULL, `Component_` CHAR(72) NOT NULL, `FileName` LONGCHAR NOT NULL LOCALIZABLE, `FileSize` LONG NOT NULL, `Version` CHAR(72), `Language` CHAR(20), `Attributes` SHORT, `Sequence` LONG NOT NULL PRIMARY KEY `File`)'
    Invoke-MsiSql $db 'CREATE TABLE `Media` (`DiskId` SHORT NOT NULL, `LastSequence` LONG NOT NULL, `DiskPrompt` CHAR(64) LOCALIZABLE, `Cabinet` CHAR(255), `VolumeLabel` CHAR(32), `Source` CHAR(72) PRIMARY KEY `DiskId`)'
    Invoke-MsiSql $db 'CREATE TABLE `Environment` (`Environment` CHAR(72) NOT NULL, `Name` CHAR(255) NOT NULL LOCALIZABLE, `Value` LONGCHAR LOCALIZABLE, `Component_` CHAR(72) NOT NULL PRIMARY KEY `Environment`)'
    Invoke-MsiSql $db 'CREATE TABLE `Upgrade` (`UpgradeCode` CHAR(38) NOT NULL, `VersionMin` CHAR(20), `VersionMax` CHAR(20), `Language` CHAR(255), `Attributes` LONG NOT NULL, `Remove` CHAR(255), `ActionProperty` CHAR(72) NOT NULL PRIMARY KEY `UpgradeCode`, `VersionMin`, `VersionMax`, `Language`, `Attributes`)'
    Invoke-MsiSql $db 'CREATE TABLE `LaunchCondition` (`Condition` CHAR(255) NOT NULL, `Description` CHAR(255) NOT NULL LOCALIZABLE PRIMARY KEY `Condition`)'
    Invoke-MsiSql $db 'CREATE TABLE `CustomAction` (`Action` CHAR(72) NOT NULL, `Type` SHORT NOT NULL, `Source` CHAR(72), `Target` LONGCHAR PRIMARY KEY `Action`)'
    Invoke-MsiSql $db 'CREATE TABLE `InstallExecuteSequence` (`Action` CHAR(72) NOT NULL, `Condition` CHAR(255), `Sequence` SHORT PRIMARY KEY `Action`)'
    Invoke-MsiSql $db 'CREATE TABLE `AdminExecuteSequence` (`Action` CHAR(72) NOT NULL, `Condition` CHAR(255), `Sequence` SHORT PRIMARY KEY `Action`)'

    $properties = @(
        @('ProductCode', $ProductCode),
        @('ProductLanguage', '1033'),
        @('ProductName', 'Fughetta Service'),
        @('ProductVersion', $Version),
        @('Manufacturer', 'FantasticFugue'),
        @('UpgradeCode', $UpgradeCode),
        @('ALLUSERS', '1'),
        @('SecureCustomProperties', 'OLDERVERSIONBEINGUPGRADED;NEWERVERSIONDETECTED')
    )
    foreach ($p in $properties) {
        Add-MsiRow $installer $db 'Property' @('Property', 'Value') @($p[0], $p[1])
    }

    Add-MsiRow $installer $db 'Upgrade' @('UpgradeCode', 'VersionMin', 'VersionMax', 'Language', 'Attributes', 'Remove', 'ActionProperty') `
        @($UpgradeCode, $Version, $null, $null, 2, $null, 'NEWERVERSIONDETECTED')
    Add-MsiRow $installer $db 'Upgrade' @('UpgradeCode', 'VersionMin', 'VersionMax', 'Language', 'Attributes', 'Remove', 'ActionProperty') `
        @($UpgradeCode, '0.0.0', $Version, $null, 768, $null, 'OLDERVERSIONBEINGUPGRADED')
    Add-MsiRow $installer $db 'LaunchCondition' @('Condition', 'Description') `
        @('NOT NEWERVERSIONDETECTED', 'A newer Fughetta Service is already installed.')

    Add-MsiRow $installer $db 'Directory' @('Directory', 'Directory_Parent', 'DefaultDir') @('TARGETDIR', $null, 'SourceDir')
    Add-MsiRow $installer $db 'Directory' @('Directory', 'Directory_Parent', 'DefaultDir') @('ProgramFiles64Folder', 'TARGETDIR', '.:PFiles64')
    Add-MsiRow $installer $db 'Directory' @('Directory', 'Directory_Parent', 'DefaultDir') @('INSTALLFOLDER', 'ProgramFiles64Folder', 'Fughetta')

    Add-MsiRow $installer $db 'Feature' @('Feature', 'Feature_Parent', 'Title', 'Description', 'Display', 'Level', 'Directory_', 'Attributes') `
        @('Complete', $null, 'Fughetta Service', 'Fughetta Service', 1, 1, 'INSTALLFOLDER', 0)

    Add-MsiRow $installer $db 'Component' @('Component', 'ComponentId', 'Directory_', 'Attributes', 'Condition', 'KeyPath') `
        @('PathEnvironment', $PathComponentGuid, 'INSTALLFOLDER', 256, $null, $null)
    Add-MsiRow $installer $db 'FeatureComponents' @('Feature_', 'Component_') @('Complete', 'PathEnvironment')
    Add-MsiRow $installer $db 'Environment' @('Environment', 'Name', 'Value', 'Component_') `
        @('EnvPath', '=*PATH', '[~];[INSTALLFOLDER]bin', 'PathEnvironment')

    $dirMap = @{ '' = 'INSTALLFOLDER' }
    $dirCounter = 0

    function Ensure-MsiDirectory {
        param([string]$RelDir)
        if ($dirMap.ContainsKey($RelDir)) {
            return $dirMap[$RelDir]
        }
        $parentRel = Split-Path -Parent $RelDir
        if ($null -eq $parentRel) { $parentRel = '' }
        $parentId = Ensure-MsiDirectory -RelDir $parentRel
        $leaf = Split-Path -Leaf $RelDir
        $script:dirCounter++
        $dirId = "Dir_$($script:dirCounter)"
        $shortName = "d$($script:dirCounter.ToString('D5'))"
        Add-MsiRow $installer $db 'Directory' @('Directory', 'Directory_Parent', 'DefaultDir') `
            @($dirId, $parentId, "$shortName|$leaf")
        $dirMap[$RelDir] = $dirId
        return $dirId
    }

    $files = Get-ChildItem -LiteralPath $StageDir -Recurse -File | Sort-Object FullName
    if ($files.Count -eq 0) {
        throw "Stage directory '$StageDir' contains no files"
    }

    $ddfLines = New-Object System.Collections.Generic.List[string]
    $ddfLines.Add('.OPTION EXPLICIT')
    $ddfLines.Add(".Set CabinetNameTemplate=fughetta.cab")
    $ddfLines.Add(".Set DiskDirectoryTemplate=$WorkDir")
    $ddfLines.Add('.Set CompressionType=MSZIP')
    $ddfLines.Add('.Set Cabinet=on')
    $ddfLines.Add('.Set Compress=on')
    $ddfLines.Add('.Set MaxDiskSize=0')
    $ddfLines.Add('.Set InfFileName=NUL')
    $ddfLines.Add('.Set RptFileName=NUL')

    $seq = 0
    foreach ($file in $files) {
        $seq++
        $relPath = $file.FullName.Substring($StageDir.Length + 1)
        $relDir = Split-Path -Parent $relPath
        if ($null -eq $relDir) { $relDir = '' }
        $dirId = Ensure-MsiDirectory -RelDir $relDir

        $fileId = "File_$seq"
        $compId = "Comp_$seq"
        $compGuid = New-DeterministicGuid -Seed ($relPath.Replace('\', '/').ToLowerInvariant())
        $shortFile = "f$($seq.ToString('D5')).dat"

        Add-MsiRow $installer $db 'Component' @('Component', 'ComponentId', 'Directory_', 'Attributes', 'Condition', 'KeyPath') `
            @($compId, $compGuid, $dirId, 256, $null, $fileId)
        Add-MsiRow $installer $db 'FeatureComponents' @('Feature_', 'Component_') @('Complete', $compId)
        Add-MsiRow $installer $db 'File' @('File', 'Component_', 'FileName', 'FileSize', 'Version', 'Language', 'Attributes', 'Sequence') `
            @($fileId, $compId, "$shortFile|$($file.Name)", [int]$file.Length, $null, $null, 16384, $seq)

        $ddfLines.Add("`"$($file.FullName)`" `"$fileId`"")
    }

    Add-MsiRow $installer $db 'Media' @('DiskId', 'LastSequence', 'DiskPrompt', 'Cabinet', 'VolumeLabel', 'Source') `
        @(1, $seq, $null, '#fughetta.cab', $null, $null)

    Add-MsiRow $installer $db 'CustomAction' @('Action', 'Type', 'Source', 'Target') `
        @('SetScPath', 51, 'SC_EXE', '[System64Folder]sc.exe')
    Add-MsiRow $installer $db 'CustomAction' @('Action', 'Type', 'Source', 'Target') `
        @('SetPowerShellPath', 51, 'POWERSHELL_EXE', '[System64Folder]WindowsPowerShell\v1.0\powershell.exe')
    Add-MsiRow $installer $db 'CustomAction' @('Action', 'Type', 'Source', 'Target') `
        @('StopExistingService', 3186, 'SC_EXE', 'stop fughetta-service-default')
    Add-MsiRow $installer $db 'CustomAction' @('Action', 'Type', 'Source', 'Target') `
        @('InitializeWorkspace', 3122, 'POWERSHELL_EXE', '-NoLogo -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File "[INSTALLFOLDER]share\fughetta-service\initialize.ps1" -Prefix "[INSTALLFOLDER]." -Workspace "[CommonAppDataFolder]Fughetta\default"')
    Add-MsiRow $installer $db 'CustomAction' @('Action', 'Type', 'Source', 'Target') `
        @('UninstallService', 3122, 'POWERSHELL_EXE', '-NoLogo -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File "[INSTALLFOLDER]share\fughetta-service\uninstall.ps1"')

    $sequence = @(
        @('FindRelatedProducts', $null, 100),
        @('LaunchConditions', $null, 200),
        @('ValidateProductID', $null, 700),
        @('CostInitialize', $null, 800),
        @('FileCost', $null, 900),
        @('CostFinalize', $null, 1000),
        @('InstallValidate', $null, 1400),
        @('InstallInitialize', $null, 1500),
        @('RemoveExistingProducts', $null, 1525),
        @('ProcessComponents', $null, 1600),
        @('UnpublishFeatures', $null, 1800),
        @('RemoveEnvironmentStrings', $null, 3300),
        @('SetScPath', $null, 3350),
        @('SetPowerShellPath', $null, 3400),
        @('StopExistingService', $null, 3420),
        @('UninstallService', 'Installed AND REMOVE="ALL" AND NOT UPGRADINGPRODUCTCODE', 3450),
        @('RemoveFiles', $null, 3500),
        @('InstallFiles', $null, 4000),
        @('WriteEnvironmentStrings', $null, 5200),
        @('InitializeWorkspace', 'NOT REMOVE="ALL"', 5800),
        @('RegisterUser', $null, 6000),
        @('RegisterProduct', $null, 6100),
        @('PublishFeatures', $null, 6300),
        @('PublishProduct', $null, 6400),
        @('InstallFinalize', $null, 6600)
    )
    foreach ($step in $sequence) {
        Add-MsiRow $installer $db 'InstallExecuteSequence' @('Action', 'Condition', 'Sequence') @($step[0], $step[1], $step[2])
    }

    $adminSequence = @(
        @('CostInitialize', $null, 800),
        @('FileCost', $null, 900),
        @('CostFinalize', $null, 1000),
        @('InstallValidate', $null, 1400),
        @('InstallInitialize', $null, 1500),
        @('InstallAdminPackage', $null, 3900),
        @('InstallFiles', $null, 4000),
        @('InstallFinalize', $null, 6600)
    )
    foreach ($step in $adminSequence) {
        Add-MsiRow $installer $db 'AdminExecuteSequence' @('Action', 'Condition', 'Sequence') @($step[0], $step[1], $step[2])
    }

    $ddfPath = Join-Path $WorkDir 'fughetta.ddf'
    [System.IO.File]::WriteAllLines($ddfPath, $ddfLines, (New-Object System.Text.UTF8Encoding($false)))
    & makecab.exe /F $ddfPath | Out-Null
    if ($LASTEXITCODE -ne 0) {
        throw "makecab.exe failed with exit code $LASTEXITCODE"
    }
    $cabPath = Join-Path $WorkDir 'fughetta.cab'
    if (-not (Test-Path -LiteralPath $cabPath)) {
        throw "makecab.exe did not produce $cabPath"
    }

    $streamRec = $installer.CreateRecord(2)
    try {
        Set-ComProperty $streamRec 'StringData' @(1, 'fughetta.cab')
        [void]$streamRec.GetType().InvokeMember('SetStream', 'InvokeMethod', $null, $streamRec, @([int]2, [string]$cabPath))
        Invoke-MsiSql -Database $db -Sql 'INSERT INTO `_Streams` (`Name`, `Data`) VALUES (?, ?)' -Record $streamRec
    } finally {
        [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($streamRec)
    }

    $sum = $db.SummaryInformation(20)
    try {
        Set-ComProperty $sum 'Property' @(1, 1252)
        Set-ComProperty $sum 'Property' @(2, 'Installation Database')
        Set-ComProperty $sum 'Property' @(3, 'Fughetta Service')
        Set-ComProperty $sum 'Property' @(4, 'FantasticFugue')
        Set-ComProperty $sum 'Property' @(5, 'Installer')
        Set-ComProperty $sum 'Property' @(6, 'Fughetta workspace source, semantic analysis, and build service')
        Set-ComProperty $sum 'Property' @(7, 'x64;1033')
        Set-ComProperty $sum 'Property' @(9, $PackageCode)
        Set-ComProperty $sum 'Property' @(14, 500)
        Set-ComProperty $sum 'Property' @(15, 2)
        Set-ComProperty $sum 'Property' @(18, 'Windows Installer')
        Set-ComProperty $sum 'Property' @(19, 2)
        $sum.Persist()
    } finally {
        [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($sum)
    }

    $db.Commit()
} finally {
    if ($null -ne $db) { [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($db) }
    if ($null -ne $installer) { [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($installer) }
    if (Test-Path -LiteralPath $WorkDir) {
        Remove-Item -LiteralPath $WorkDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

if ($ReleaseUrl -and $WingetOutDir) {
    [System.IO.Directory]::CreateDirectory($WingetOutDir) | Out-Null
    $msiName = Split-Path -Leaf $OutputPath
    $url = "$($ReleaseUrl.TrimEnd('/'))/$msiName"
    $sha256 = (Get-FileHash -LiteralPath $OutputPath -Algorithm SHA256).Hash.ToUpperInvariant()
    $templatesDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'winget'
    foreach ($tmpl in @(
        'FantasticFugue.FughettaService.yaml.in',
        'FantasticFugue.FughettaService.installer.yaml.in',
        'FantasticFugue.FughettaService.locale.en-US.yaml.in'
    )) {
        $src = Join-Path $templatesDir $tmpl
        $dst = Join-Path $WingetOutDir ($tmpl -replace '\.in$', '')
        $text = Get-Content -Raw -LiteralPath $src
        $text = $text.Replace('@VERSION@', $Version).Replace('@URL@', $url).Replace('@SHA256_UPPER@', $sha256)
        [System.IO.File]::WriteAllText($dst, $text, (New-Object System.Text.UTF8Encoding($false)))
    }
}
