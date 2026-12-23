$ErrorActionPreference = "Stop"

$scriptPath = Join-Path $PSScriptRoot "usage_sync.py"
$pythonw = (Get-Command pythonw.exe -ErrorAction SilentlyContinue).Source
if (-not $pythonw) {
    $pythonw = "C:\Users\Henry\.platformio\penv\Scripts\pythonw.exe"
}
if (-not (Test-Path $pythonw)) {
    throw "pythonw.exe not found. Please install Python 3."
}

$taskName = "HkEinkUsageSync"
$action = New-ScheduledTaskAction -Execute $pythonw -Argument "`"$scriptPath`"" -WorkingDirectory $PSScriptRoot
$trigger = New-ScheduledTaskTrigger -AtLogOn -User $env:USERNAME
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero) -RestartCount 3 -RestartInterval (New-TimeSpan -Minutes 1)

Register-ScheduledTask -TaskName $taskName -Action $action -Trigger $trigger -Settings $settings -Force | Out-Null
Start-ScheduledTask -TaskName $taskName
Start-Sleep -Seconds 1

try {
    $resp = Invoke-RestMethod -Uri "http://127.0.0.1:18787/health" -TimeoutSec 3
    Write-Host "HkEinkUsageSync installed & running silently at logon: $($resp | ConvertTo-Json -Compress)" -ForegroundColor Green
} catch {
    Write-Host "Task registered. Check $PSScriptRoot\usage_sync.log if not responding yet." -ForegroundColor Yellow
}
