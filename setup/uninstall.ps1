# Removes AerialWallpaper and restores the previous wallpaper, lock screen settings and TranslucentTB auto-start.
param(
    [string]$App = (Split-Path $PSScriptRoot -Parent),
    [string]$BackupDir = (Join-Path $env:LOCALAPPDATA 'AerialWallpaper\backup')
)
$ErrorActionPreference = 'Continue'
schtasks /end /tn AerialWallpaper 2>$null | Out-Null
schtasks /delete /tn AerialWallpaper /f 2>$null | Out-Null
if (Get-Process AerialWallpaper -ErrorAction SilentlyContinue) {
    # --quit also gives the taskbar back its default look
    Start-Process (Join-Path $App 'AerialWallpaper.exe') -ArgumentList '--quit' -Wait
}

$reg = Join-Path $BackupDir 'HKCU_ControlPanel_Desktop.reg'
if (Test-Path $reg) {
    reg import $reg 2>$null
    $wp = (Get-ItemProperty 'HKCU:\Control Panel\Desktop').WallPaper
    Add-Type -Namespace Aerial -Name Native -MemberDefinition '[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern bool SystemParametersInfo(uint a, uint b, string c, uint d);'
    [void][Aerial.Native]::SystemParametersInfo(0x14, 0, $wp, 3)
}
# per-monitor wallpapers, on top of the above (no file = installed by an older version: nothing else to do)
$json = Join-Path $BackupDir 'wallpapers.json'
if (Test-Path $json) {
    try {
        . (Join-Path $PSScriptRoot 'desktop-wallpaper.ps1')
        $saved = Get-Content -Raw -Encoding UTF8 $json | ConvertFrom-Json
        try { [Aerial.DesktopWallpaper]::SetPosition([int]$saved.position) }
        catch { Write-Warning "wallpaper position not restored: $($_.Exception.Message)" }
        foreach ($m in $saved.monitors) {
            if (-not $m.path) { continue }   # solid color: already restored above
            if (-not (Test-Path -LiteralPath $m.path)) {
                Write-Warning "wallpaper not restored on $($m.id): file not found: $($m.path)"
                continue
            }
            try { [Aerial.DesktopWallpaper]::SetWallpaper($m.id, $m.path) }
            catch { Write-Warning "wallpaper not restored on $($m.id): $($_.Exception.Message)" }
        }
    } catch { Write-Warning "per-monitor wallpaper restore failed: $($_.Exception.Message)" }
}
$cdm = Join-Path $BackupDir 'HKCU_ContentDeliveryManager.reg'
if (Test-Path $cdm) { reg import $cdm 2>$null }   # Spotlight settings of the lock screen

# TranslucentTB auto-start, as it was before install.ps1
$f = Join-Path $BackupDir 'TranslucentTB_startup_state.txt'
if (Test-Path $f) {
    $line = (Get-Content $f | Select-Object -First 1).Trim()
    $pfn, $state = $line -split ' ', 2
    $key = "HKCU:\Software\Classes\Local Settings\Software\Microsoft\Windows\CurrentVersion\AppModel\SystemAppData\$pfn\TranslucentTB"
    if ($state -match '^State=(\d+)$') { Set-ItemProperty $key -Name State -Value ([int]$Matches[1]) -Type DWord }
    elseif (Test-Path $key) { Remove-Item $key -Force }
    "TranslucentTB auto-start restored"
}

# AerialTaskbar.dll leaves Explorer the next time Explorer restarts (sign out or reboot).
# The lock screen image is not reverted automatically: pick one in Settings > Personalization > Lock screen.
# Optional sign-in screen policy (only if you ran elevated-setup.ps1 as admin):
#   reg delete "HKLM\SOFTWARE\Policies\Microsoft\Windows\System" /v DisableAcrylicBackgroundOnLogon /f
"AerialWallpaper removed. The folder $App was kept (delete it manually if you want)."
