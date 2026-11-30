# OPTIONAL, run as administrator: makes the sign-in (password) screen show the 1st frame sharp,
# without Windows' acrylic blur, so it is identical to the lock screen and to the desktop.
# 1) creates a System Restore point  2) backs up the policy key  3) sets the policy
# Undo: reg delete "HKLM\SOFTWARE\Policies\Microsoft\Windows\System" /v DisableAcrylicBackgroundOnLogon /f
param([string]$BackupDir = (Join-Path $env:LOCALAPPDATA 'AerialWallpaper\backup'))
$ErrorActionPreference = 'Continue'
New-Item -ItemType Directory -Force $BackupDir | Out-Null
$log = Join-Path $BackupDir 'elevated-setup.log'
function Say($m) { "$(Get-Date -Format 'HH:mm:ss') $m" | Tee-Object -FilePath $log -Append }
Say "== start (admin)"

# 1) restore point (temporarily lifting the 1-per-24h limit)
try {
    $sr = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\SystemRestore'
    $prevFreq = (Get-ItemProperty $sr -Name SystemRestorePointCreationFrequency -ErrorAction SilentlyContinue).SystemRestorePointCreationFrequency
    Set-ItemProperty $sr -Name SystemRestorePointCreationFrequency -Value 0 -Type DWord
    try { Enable-ComputerRestore -Drive "$env:SystemDrive\" -ErrorAction Stop } catch { Say "Enable-ComputerRestore: $($_.Exception.Message)" }
    Checkpoint-Computer -Description 'Before AerialWallpaper sign-in screen policy' -RestorePointType MODIFY_SETTINGS -ErrorAction Stop
    Say "restore point created"
    if ($null -eq $prevFreq) { Remove-ItemProperty $sr -Name SystemRestorePointCreationFrequency -ErrorAction SilentlyContinue }
    else { Set-ItemProperty $sr -Name SystemRestorePointCreationFrequency -Value $prevFreq -Type DWord }
} catch { Say "ERROR restore point: $($_.Exception.Message)" }

# 2) backup of the policy key
reg export 'HKLM\SOFTWARE\Policies\Microsoft\Windows\System' (Join-Path $BackupDir 'HKLM_Policies_Windows_System.reg') /y 2>&1 | Out-Null
Say "backup of HKLM\...\Policies\Microsoft\Windows\System exported"

# 3) sharp sign-in screen
$pol = 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\System'
if (-not (Test-Path $pol)) { New-Item -Path $pol -Force | Out-Null }
Set-ItemProperty $pol -Name DisableAcrylicBackgroundOnLogon -Value 1 -Type DWord
Say "DisableAcrylicBackgroundOnLogon=1"
Say "== done"
