# par.ps1: runs the command lines of a text file, several at once; stops with exit code 1 if one of them fails.
param([string]$List, [int]$Jobs = [Math]::Max(2, [int]([Environment]::ProcessorCount * 3 / 4)))
$todo = New-Object System.Collections.Queue; Get-Content $List | Where-Object { $_.Trim() } | ForEach-Object { $todo.Enqueue($_.Trim()) }
$run = @(); $bad = 0
while ($todo.Count -or $run.Count) {
    while ($todo.Count -and $run.Count -lt $Jobs -and !$bad) {
        $c = $todo.Dequeue(); $si = New-Object Diagnostics.ProcessStartInfo 'cmd.exe', ('/s /c "' + $c + '"'); $si.UseShellExecute = $false
        $p = [Diagnostics.Process]::Start($si); try { $p.PriorityClass = "BelowNormal" } catch {}; $run += [pscustomobject]@{ p = $p; c = $c } }
    Start-Sleep -Milliseconds 50
    foreach ($r in @($run | Where-Object { $_.p.HasExited })) { if ($r.p.ExitCode) { $bad = 1; Write-Host "FAILED ($($r.p.ExitCode)): $($r.c)" } }
    $run = @($run | Where-Object { !$_.p.HasExited }); if ($bad -and !$run.Count) { break }
}
exit $bad
