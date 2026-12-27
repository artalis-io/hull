# Kill any cc1 older than 10 min and record it (stall watchdog for the baseline build)
param([string]$log)
Get-CimInstance Win32_Process -Filter "Name='cc1'" | Where-Object { ((Get-Date) - $_.CreationDate).TotalMinutes -gt 10 } | ForEach-Object {
  $p = Get-Process -Id $_.ProcessId -ErrorAction SilentlyContinue
  $o = ($_.CommandLine -split ' ' | Where-Object { $_ -like '*.c' } | Select-Object -First 1)
  "$(Get-Date -Format HH:mm:ss) killed cc1 pid=$($_.ProcessId) cpu=$([int]$p.CPU)s src=$o arch=$(if ($_.CommandLine -like '*aarch64*') {'aarch64'} else {'x86_64'})" | Out-File -Append -Encoding ascii $log
  Stop-Process -Id $_.ProcessId -Force
}
