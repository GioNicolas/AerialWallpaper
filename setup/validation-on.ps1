# TEMPORARY: records the screen for 90 s at every logon and every lock (Win+L) to measure
# black flashes / jumps at boot and unlock. Results go to logs\validation\*.csv
# (analyze with: python tools\analyze_probe.py <csv>). Remove with validation-off.ps1.
param([string]$App = (Split-Path $PSScriptRoot -Parent))
$probe = Join-Path $App 'tools\FlashProbe.exe'
$out = Join-Path $App 'logs\validation'
New-Item -ItemType Directory -Force $out | Out-Null
$sid = ([Security.Principal.WindowsIdentity]::GetCurrent()).User.Value
$user = "$env:USERDOMAIN\$env:USERNAME"
$xml = @"
<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.4" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo><Description>Temporary: AerialWallpaper boot/unlock measurement</Description><URI>\AerialWallpaperValidation</URI></RegistrationInfo>
  <Triggers>
    <LogonTrigger><Enabled>true</Enabled><UserId>$user</UserId></LogonTrigger>
    <SessionStateChangeTrigger><Enabled>true</Enabled><StateChange>SessionLock</StateChange><UserId>$user</UserId></SessionStateChangeTrigger>
  </Triggers>
  <Principals><Principal id="Author"><UserId>$sid</UserId><LogonType>InteractiveToken</LogonType><RunLevel>LeastPrivilege</RunLevel></Principal></Principals>
  <Settings>
    <MultipleInstancesPolicy>Parallel</MultipleInstancesPolicy>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <ExecutionTimeLimit>PT5M</ExecutionTimeLimit>
    <Priority>4</Priority>
  </Settings>
  <Actions Context="Author"><Exec><Command>$probe</Command><Arguments>90 "$out\{t}.csv"</Arguments><WorkingDirectory>$App</WorkingDirectory></Exec></Actions>
</Task>
"@
$tmp = Join-Path $env:TEMP 'AerialWallpaperValidation.xml'
$xml | Out-File -Encoding unicode $tmp
schtasks /create /tn AerialWallpaperValidation /xml $tmp /f | Out-Null
$ok = $LASTEXITCODE -eq 0
Remove-Item $tmp
if (-not $ok) { throw 'failed to register the validation task' }
"validation on: reboot and sign in, then Win+L and unlock. Results in $out"
