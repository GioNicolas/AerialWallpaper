# Installs AerialWallpaper for the current user (no admin rights needed).
#  - backs up the previous state (wallpaper/lock screen registry, TranscodedWallpaper)
#  - renders the 1st video frame EXACTLY as the player does, one per connected monitor, and uses it
#    as that monitor's static wallpaper; the lock screen gets the primary monitor's (pixel-perfect continuity)
#  - run it again after changing monitors or videos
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
# Video2..Video8 are optional: a missing file only means that monitor shows the primary video
foreach ($i in 2..8) {
    $extra = (Get-IniValue "Video$i" '').Trim('"')
    if (-not $extra) { continue }
    if (-not [IO.Path]::IsPathRooted($extra)) { $extra = Join-Path $App $extra }
    if (-not (Test-Path -LiteralPath $extra -PathType Leaf)) {
        Write-Warning "Video$i not found: $extra (that monitor will show the primary video)"
    }
}
$taskbar = (Get-IniValue 'TransparentTaskbar' '1') -ne '0'

New-Item -ItemType Directory -Force $BackupDir | Out-Null
. (Join-Path $PSScriptRoot 'desktop-wallpaper.ps1')

# ---------- backup of the current state (first install only: reinstalling keeps the original)
# Per-monitor wallpapers. A registry backup without this file means an older version already replaced the
# wallpaper, so the current one is ours and must not be recorded as the original. When the file exists, only
# monitors it does not know yet are added. A failure stops here, before anything is modified.
$json = Join-Path $BackupDir 'wallpapers.json'
$hasJson = Test-Path $json
if ($hasJson -or -not (Test-Path (Join-Path $BackupDir 'HKCU_ControlPanel_Desktop.reg'))) {
    try {
        $themes = Join-Path $env:APPDATA 'Microsoft\Windows\Themes\'
        $old = $null
        $entries = @()
        if ($hasJson) {
            $old = Get-Content -Raw -Encoding UTF8 $json -ErrorAction Stop | ConvertFrom-Json
            $entries = @($old.monitors)
        }
        $known = @($entries | ForEach-Object { $_.id })
        $current = @([Aerial.DesktopWallpaper]::GetMonitors())
        if (-not $current.Count) { throw 'Windows reported no monitor' }
        $added = 0
        foreach ($m in $current) {
            if ($known -contains $m.Id) { continue }
            $path = $m.Path
            if ($hasJson -and $path -and [IO.Path]::GetFileName($path) -like 'first-frame*.png') { continue }   # ours
            # files under Themes are Windows' own cache and get overwritten: keep a copy
            if ($path -and $path.StartsWith($themes, [StringComparison]::OrdinalIgnoreCase) -and (Test-Path -LiteralPath $path)) {
                $ext = [IO.Path]::GetExtension($path)
                if (-not $ext) { $ext = '.jpg' }
                $copy = Join-Path $BackupDir "wallpaper-$($entries.Count + 1)$ext"
                Copy-Item -LiteralPath $path $copy -Force -ErrorAction Stop
                $path = $copy
            }
            $entries += @{ id = $m.Id; path = $path }
            $added++
        }
        if ($added) {
            $position = if ($hasJson) { $old.position } else { [Aerial.DesktopWallpaper]::GetPosition() }
            # written aside and then renamed: a truncated file never counts as a backup
            $tmpJson = "$json.tmp"
            @{ position = $position; monitors = $entries } |
                ConvertTo-Json -Depth 3 | Set-Content -Encoding UTF8 $tmpJson -ErrorAction Stop
            if ($hasJson) { [IO.File]::Replace($tmpJson, $json, [NullString]::Value) }
            else { Move-Item -LiteralPath $tmpJson $json -ErrorAction Stop }
        }
    } catch { throw "wallpaper backup failed, nothing was changed ($json): $($_.Exception.Message)" }
}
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

# ---------- 1st frame of each monitor, rendered by the player itself
$media = Join-Path $App 'media'
New-Item -ItemType Directory -Force $media | Out-Null
# numbered like Video, Video2..: primary (at 0,0) first, then left to right, top to bottom
try {
    $monitors = @([Aerial.DesktopWallpaper]::GetMonitors() |
        Sort-Object @{ Expression = { $_.Left -ne 0 -or $_.Top -ne 0 } }, Left, Top)
} catch {
    Write-Warning "could not list the monitors, using the primary only: $($_.Exception.Message)"
    $monitors = @()
}
$frames = @()
for ($i = 0; $i -lt [Math]::Max(1, $monitors.Count); $i++) {
    $png = Join-Path $media "first-frame-$($i + 1).png"
    $frames += $png
    if ($SkipSnapshot -and (Test-Path $png)) { continue }
    $bmp = Join-Path $media 'first-frame.bmp'
    Remove-Item $bmp -ErrorAction SilentlyContinue
    $arguments = @('--snapshot', "`"$bmp`"")
    if ($monitors.Count) {
        $m = $monitors[$i]   # any point inside the monitor: its center, in physical pixels
        $arguments += '--at', "$($m.Left + [Math]::Floor($m.Width / 2)),$($m.Top + [Math]::Floor($m.Height / 2))"
    }
    $p = Start-Process $exe -ArgumentList $arguments -PassThru
    if (-not $p.WaitForExit(60000)) { $p.Kill(); throw 'the player timed out rendering the 1st frame (see logs\snapshot.log)' }
    if (-not (Test-Path $bmp)) { throw 'the player did not produce the 1st frame (see logs\snapshot.log)' }
    Add-Type -AssemblyName System.Drawing
    $img = [System.Drawing.Image]::FromFile($bmp)
    $img.Save($png, [System.Drawing.Imaging.ImageFormat]::Png)   # lossless
    $img.Dispose()
    Remove-Item $bmp
}
$first = Join-Path $media 'first-frame.png'   # primary: lock screen (and tools\verify_static.py)
Copy-Item $frames[0] $first -Force

# ---------- static wallpaper = 1st frame of each monitor ("Fill")
Add-Type -Namespace Aerial -Name Native -MemberDefinition @'
[DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
public static extern bool SystemParametersInfo(uint a, uint b, string c, uint d);
'@
Set-ItemProperty 'HKCU:\Control Panel\Desktop' -Name WallpaperStyle -Value '10'
Set-ItemProperty 'HKCU:\Control Panel\Desktop' -Name TileWallpaper -Value '0'
Set-ItemProperty 'HKCU:\Control Panel\Desktop' -Name JPEGImportQuality -Value 100 -Type DWord
[void][Aerial.Native]::SystemParametersInfo(0x14, 0, $first, 3)   # SPI_SETDESKWALLPAPER | UPDATEINIFILE | SENDCHANGE
# then each monitor gets its own; the primary goes last
if ($monitors.Count) {
    try {
        [Aerial.DesktopWallpaper]::SetPosition(4)   # fill
        for ($i = $monitors.Count - 1; $i -ge 0; $i--) { [Aerial.DesktopWallpaper]::SetWallpaper($monitors[$i].Id, $frames[$i]) }
    } catch { Write-Warning "per-monitor wallpaper failed (all monitors show the primary's): $($_.Exception.Message)" }
}

# ---------- lock / sign-in screen = 1st frame of the primary (per-user WinRT API)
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
