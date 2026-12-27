param($exe)
$p = 'C:\probe\na\at3file'
function obs { [System.IO.File]::GetLastAccessTime($p).ToString('yyyy-MM-dd HH:mm:ss') }
foreach ($mode in 'none','stat','read','noatime','blobflags','restore') {
  & $exe mk C:/probe/na/at3file | Out-Null
  Start-Sleep -Milliseconds 300; $b = obs
  if ($mode -ne 'none') { $o = & $exe $mode C:/probe/na/at3file; $rc=$LASTEXITCODE } else { $o=''; $rc=0 }
  Start-Sleep -Seconds 2; $a = obs; Start-Sleep -Seconds 1; $a2 = obs
  "{0,-10} rc={1,-5} before={2} after={3} later={4} {5}" -f $mode,$rc,$b,$a,$a2,$o
}
Remove-Item $p
