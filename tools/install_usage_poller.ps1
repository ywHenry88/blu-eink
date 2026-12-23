$ErrorActionPreference = "Stop"
$scriptPath = Join-Path $PSScriptRoot "usage_poller.py"

$pythonw = (Get-Command pythonw.exe -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Source)
if (-not $pythonw) {
    foreach ($cand in @(
        "$env:USERPROFILE\anaconda3\pythonw.exe",
        "$env:LOCALAPPDATA\Programs\Python\Python312\pythonw.exe",
        "$env:LOCALAPPDATA\Programs\Python\Python311\pythonw.exe"
    )) {
        if (Test-Path $cand) { $pythonw = $cand; break }
    }
}
if (-not $pythonw) { throw "pythonw.exe not found." }

$startupDir = [Environment]::GetFolderPath("Startup")
$lnkPath = Join-Path $startupDir "HkEinkUsagePoller.lnk"
$wsh = New-Object -ComObject WScript.Shell
$sc = $wsh.CreateShortcut($lnkPath)
$sc.TargetPath = $pythonw
$sc.Arguments = "`"$scriptPath`""
$sc.WorkingDirectory = (Split-Path $PSScriptRoot -Parent)
$sc.WindowStyle = 7
$sc.Description = "HkEink background AGY & Gemini usage poller"
$sc.Save()

Get-CimInstance Win32_Process | Where-Object { $_.CommandLine -match 'usage_poller\.py' } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
Start-Process -FilePath $pythonw -ArgumentList "`"$scriptPath`"" -WorkingDirectory (Split-Path $PSScriptRoot -Parent) -WindowStyle Hidden
Start-Sleep -Seconds 2

$resp = Invoke-RestMethod -Uri "http://127.0.0.1:18787/health" -TimeoutSec 5
Write-Output "HkEinkUsagePoller installed in Startup & running silently: $($resp | ConvertTo-Json -Compress)"
