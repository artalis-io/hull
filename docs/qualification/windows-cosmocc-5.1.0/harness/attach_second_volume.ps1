$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
"admin=$isAdmin"
if (-not $isAdmin) { exit 1 }
$vhd = 'C:\probe\hull1375-second-volume.vhdx'
if (-not (Test-Path V:\)) {
  @"
create vdisk file="$vhd" maximum=2048 type=expandable
select vdisk file="$vhd"
attach vdisk
create partition primary
format fs=ntfs quick label=HULL1375
assign letter=V
"@ | Set-Content -Encoding ascii C:\probe\vhd.txt
  diskpart /s C:\probe\vhd.txt | Select-Object -Last 4
}
Get-Volume -DriveLetter V | Format-Table -AutoSize DriveLetter,FileSystem,DriveType,Size | Out-String
fsutil behavior query disablelastaccess
