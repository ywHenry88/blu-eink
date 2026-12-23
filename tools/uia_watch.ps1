$ErrorActionPreference = "SilentlyContinue"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes

$root = [System.Windows.Automation.AutomationElement]::RootElement
$trueCond = [System.Windows.Automation.Condition]::TrueCondition
$textCond = New-Object System.Windows.Automation.PropertyCondition(
    [System.Windows.Automation.AutomationElement]::ControlTypeProperty,
    [System.Windows.Automation.ControlType]::Text
)
$lastSig = @{}

while ($true) {
    try {
        $wins = $root.FindAll([System.Windows.Automation.TreeScope]::Children, $trueCond)
        foreach ($w in $wins) {
            try {
                $pid_ = $w.Current.ProcessId
                if ($pid_ -le 0) { continue }
                $p = Get-Process -Id $pid_ -ErrorAction SilentlyContinue
                if (-not $p) { continue }
                $pname = $p.ProcessName
                $wname = $w.Current.Name

                $isTarget = ($pname -match '^(Gemini|Antigravity)$') -or (
                    ($pname -match '^(chrome|msedge)$') -and ($wname -match 'Gemini|Antigravity|Google One|Usage')
                )
                if (-not $isTarget) { continue }

                $els = $w.FindAll([System.Windows.Automation.TreeScope]::Descendants, $textCond)
                if (-not $els -or $els.Count -eq 0) { continue }

                $lines = New-Object System.Collections.Generic.List[string]
                $hit = $false
                foreach ($e in $els) {
                    $n = $e.Current.Name
                    if ($n) {
                        $lines.Add($n)
                        if (-not $hit -and ($n -match 'Current usage|Weekly limit|Weekly Limit Remaining|Five Hour Limit Remaining')) {
                            $hit = $true
                        }
                    }
                }
                if (-not $hit) { continue }

                $joined = ($lines -join "`n")
                $key = "$pname`:$pid_"
                if ($lastSig[$key] -ne $joined) {
                    $lastSig[$key] = $joined
                    $obj = @{ app = $pname; text = $joined } | ConvertTo-Json -Compress
                    [Console]::Out.WriteLine($obj)
                    [Console]::Out.Flush()
                }
            } catch {}
        }
    } catch {}
    Start-Sleep -Seconds 4
}
