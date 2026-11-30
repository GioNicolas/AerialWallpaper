# Installs AerialWallpaper for the current user (no admin rights needed).
#  - backs up the previous state (wallpaper/lock screen registry, TranscodedWallpaper)
#  - renders the 1st video frame EXACTLY as the player does and uses it as the static
#    wallpaper + lock screen image (pixel-perfect continuity)
#  - registers a logon task with normal priority (Task Scheduler defaults to "below normal")
#  - if the transparent taskbar is enabled and TranslucentTB is installed, turns off
#    TranslucentTB's auto-start (both would fight over the same taskbar); uninstall.ps1 restores it
param(
    [string]$App = (Split-Path $PSScriptRoot -Parent),
    [string]$BackupDir = (Join-Path $env:LOCALAPPDATA 'AerialWallpaper\backup'),
    [switch]$SkipSnapshot,
    [switch]$KeepTranslucentTB
)
$ErrorActionPreference = 'Continue'   # schtasks/reg write to stderr; real failures are checked below
$App = (Resolve-Path $App).Path
$exe = Join-Path $App 'AerialWallpaper.exe'
if (-not (Test-Path $exe)) { throw "AerialWallpaper.exe not found in $App (build it or download a release)" }

# ---------- settings that matter here (aerial.ini, section [Wallpaper])
function Get-IniValue($key, $default) {
    $ini = Join-Path $App 'aerial.ini'
    if (Test-Path $ini) {
        foreach ($line in Get-Content $ini) {
            if ($line -match "^\s*$key\s*=\s*(.*?)\s*$") { return $Matches[1] }
        }
    }
    return $default
}
$video = Get-IniValue 'Video' 'media\aerial.mp4'
if (-not [IO.Path]::IsPathRooted($video)) { $video = Join-Path $App $video }
if (-not (Test-Path $video)) {
    throw "video not found: $video`nPut a looping H.264 MP4 there (see tools\prepare-video.ps1 and the README)."
}
$taskbar = (Get-IniValue 'TransparentTaskbar' '1') -ne '0'

New-Item -ItemType Directory -Force $BackupDir | Out-Null

# ---------- backup of the current state (first install only: reinstalling keeps the original)
function Backup-Reg($key, $name) {
    $f = Join-Path $BackupDir $name
    if (-not (Test-Path $f)) { reg export $key $f /y 2>$null | Out-Null }
}
Backup-Reg 'HKCU\Control Panel\Desktop' 'HKCU_ControlPanel_Desktop.reg'
Backup-Reg 'HKCU\Software\Microsoft\Windows\CurrentVersion\Lock Screen' 'HKCU_LockScreen.reg'
Backup-Reg 'HKCU\Software\Microsoft\Windows\CurrentVersion\ContentDeliveryManager' 'HKCU_ContentDeliveryManager.reg'
$tw = Join-Path $env:APPDATA 'Microsoft\Windows\Themes\TranscodedWallpaper'
if ((Test-Path $tw) -and -not (Test-Path (Join-Path $BackupDir 'TranscodedWallpaper'))) { Copy-Item $tw $BackupDir }

# ---------- TranslucentTB: keep it installed, only disable its auto-start
# (same thing as Settings > Apps > Startup; the Store app reads State=1 as "disabled by user")
if ($taskbar -and -not $KeepTranslucentTB) {
    foreach ($pkg in Get-AppxPackage -Name '*TranslucentTB*' -ErrorAction SilentlyContinue) {
        $key = "HKCU:\Software\Classes\Local Settings\Software\Microsoft\Windows\CurrentVersion\AppModel\SystemAppData\$($pkg.PackageFamilyName)\TranslucentTB"
        $f = Join-Path $BackupDir 'TranslucentTB_startup_state.txt'
        if (-not (Test-Path $f)) {
            $old = Get-ItemProperty $key -ErrorAction SilentlyContinue
            $(if ($old -and $null -ne $old.State) { "$($pkg.PackageFamilyName) State=$($old.State)" } else { "$($pkg.PackageFamilyName) none" }) | Out-File -Encoding utf8 $f
        }
        New-Item -Force $key | Out-Null
        Set-ItemProperty $key -Name State -Value 1 -Type DWord
        "TranslucentTB auto-start disabled (the app stays installed)"
    }
    Get-Process TranslucentTB -ErrorAction SilentlyContinue | ForEach-Object {
        $_.CloseMainWindow() | Out-Null; Start-Sleep 1; if (-not $_.HasExited) { $_ | Stop-Process -Force }
    }
}

if (Get-Process AerialWallpaper -ErrorAction SilentlyContinue) { Start-Process $exe -ArgumentList '--quit' -Wait }

# ---------- 1st frame rendered by the player itself
$first = Join-Path $App 'media\first-frame.png'
if (-not $SkipSnapshot -or -not (Test-Path $first)) {
    $bmp = Join-Path $App 'media\first-frame.bmp'
    New-Item -ItemType Directory -Force (Split-Path $first) | Out-Null
    Start-Process $exe -ArgumentList '--snapshot', "`"$bmp`"" -Wait
    if (-not (Test-Path $bmp)) { throw 'the player did not produce the 1st frame (see logs\aerial.log)' }
    Add-Type -AssemblyName System.Drawing
    $img = [System.Drawing.Image]::FromFile($bmp)
    $img.Save($first, [System.Drawing.Imaging.ImageFormat]::Png)   # lossless
    $img.Dispose()
    Remove-Item $bmp
}

# ---------- static wallpaper = 1st frame ("Fill")
Add-Type -Namespace Aerial -Name Native -MemberDefinition @'
[DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
public static extern bool SystemParametersInfo(uint a, uint b, string c, uint d);
'@
Set-ItemProperty 'HKCU:\Control Panel\Desktop' -Name WallpaperStyle -Value '10'
Set-ItemProperty 'HKCU:\Control Panel\Desktop' -Name TileWallpaper -Value '0'
Set-ItemProperty 'HKCU:\Control Panel\Desktop' -Name JPEGImportQuality -Value 100 -Type DWord
[void][Aerial.Native]::SystemParametersInfo(0x14, 0, $first, 3)   # SPI_SETDESKWALLPAPER | UPDATEINIFILE | SENDCHANGE

# ---------- lock / sign-in screen = 1st frame (per-user WinRT API)
Add-Type -AssemblyName System.Runtime.WindowsRuntime
$null = [Windows.Storage.StorageFile, Windows.Storage, ContentType = WindowsRuntime]
$null = [Windows.System.UserProfile.LockScreen, Windows.System.UserProfile, ContentType = WindowsRuntime]
$asTask = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1' })[0]
$asTaskAction = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncAction' })[0]
$op = [Windows.Storage.StorageFile]::GetFileFromPathAsync($first)
$t = $asTask.MakeGenericMethod([Windows.Storage.StorageFile]).Invoke($null, @($op)); $t.Wait()
$t2 = $asTaskAction.Invoke($null, @([Windows.System.UserProfile.LockScreen]::SetImageFileAsync($t.Result))); $t2.Wait()
# no Spotlight / tips on top of the image
$cdm = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\ContentDeliveryManager'
if (Test-Path $cdm) {
    Set-ItemProperty $cdm -Name RotatingLockScreenEnabled -Value 0 -Type DWord
    Set-ItemProperty $cdm -Name RotatingLockScreenOverlayEnabled -Value 0 -Type DWord
}

# ---------- logon task (normal priority, no delay, automatic restart)
$sid = ([Security.Principal.WindowsIdentity]::GetCurrent()).User.Value
$user = "$env:USERDOMAIN\$env:USERNAME"
$taskXml = @"
<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.4" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo><Description>Native animated wallpaper (Media Foundation + DirectComposition). See $App\README.md</Description><URI>\AerialWallpaper</URI></RegistrationInfo>
  <Triggers><LogonTrigger><Enabled>true</Enabled><UserId>$user</UserId></LogonTrigger></Triggers>
  <Principals><Principal id="Author"><UserId>$sid</UserId><LogonType>InteractiveToken</LogonType><RunLevel>LeastPrivilege</RunLevel></Principal></Principals>
  <Settings>
    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <AllowHardTerminate>true</AllowHardTerminate>
    <StartWhenAvailable>false</StartWhenAvailable>
    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>
    <IdleSettings><StopOnIdleEnd>false</StopOnIdleEnd><RestartOnIdle>false</RestartOnIdle></IdleSettings>
    <AllowStartOnDemand>true</AllowStartOnDemand>
    <Enabled>true</Enabled>
    <Hidden>false</Hidden>
    <RunOnlyIfIdle>false</RunOnlyIfIdle>
    <DisallowStartOnRemoteAppSession>false</DisallowStartOnRemoteAppSession>
    <UseUnifiedSchedulingEngine>true</UseUnifiedSchedulingEngine>
    <WakeToRun>false</WakeToRun>
    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>
    <Priority>4</Priority>
    <RestartOnFailure><Interval>PT1M</Interval><Count>3</Count></RestartOnFailure>
  </Settings>
  <Actions Context="Author"><Exec><Command>$exe</Command><WorkingDirectory>$App</WorkingDirectory></Exec></Actions>
</Task>
"@
$tmp = Join-Path $env:TEMP 'AerialWallpaper.task.xml'
$taskXml | Out-File -Encoding unicode $tmp
schtasks /create /tn AerialWallpaper /xml $tmp /f | Out-Null
$ok = $LASTEXITCODE -eq 0
Remove-Item $tmp
if (-not $ok) { throw 'failed to register the logon task' }

schtasks /run /tn AerialWallpaper | Out-Null
"installed: $exe (backup of the previous state in $BackupDir)"
