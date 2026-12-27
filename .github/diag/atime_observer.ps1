param($exe, $dir)
$p = Join-Path $dir 'atfile'
$u = $p -replace '\\','/'
function obs { [System.IO.File]::GetLastAccessTime($p).ToString('yyyy-MM-dd HH:mm:ss') }
foreach ($mode in 'none','stat','fdread','blobflags','noatime') {
  & $exe mk $u | Out-Null
  Start-Sleep -Milliseconds 300; $b = obs
  if ($mode -ne 'none') { $o = & $exe $mode $u; $rc = $LASTEXITCODE } else { $o = ''; $rc = 0 }
  Start-Sleep -Seconds 2; $a = obs
  "{0,-10} rc={1,-5} before={2} after={3} moved={4} {5}" -f $mode, $rc, $b, $a, ($a -ne $b), $o
}
Remove-Item $p
