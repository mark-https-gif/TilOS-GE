# TilOS GE - write bootable USB (disk 1, FAT32/MBR) with signed EFI files.
# Run as Administrator. Target disk is autodetected by index + USB interface.
param(
    [int]$DiskIndex = 1,
    [string]$SourceDir = "$PSScriptRoot\..\dist\esp",
    [string]$DriveLetter = "D"
)
$ErrorActionPreference = "Stop"
Start-Transcript -Path "$env:TEMP\tilos_usb.log" -Force | Out-Null

$disk = Get-CimInstance Win32_DiskDrive | Where-Object { $_.Index -eq $DiskIndex }
if (-not $disk) { throw "Disk $DiskIndex not found" }
if ($disk.InterfaceType -ne "USB") { throw "Disk $DiskIndex is not USB ($($disk.InterfaceType)); abort" }
if ($disk.Size -lt 2GB) { throw "Disk $DiskIndex is too small ($($disk.Size))" }

if (-not (Test-Path (Join-Path $SourceDir "EFI\BOOT\BOOTX64.EFI"))) {
    throw "SourceDir has no EFI\BOOT\BOOTX64.EFI: $SourceDir"
}

$dp = Join-Path $env:TEMP "tilos_diskpart.txt"
@"
select disk $DiskIndex
clean
convert mbr
create partition primary
select partition 1
active
format fs=fat32 quick label=TILOS_ESP
assign letter=$DriveLetter
exit
"@ | Set-Content -Path $dp -Encoding Ascii

Write-Host "Running diskpart on disk $DiskIndex ..."
$out = & diskpart.exe /s $dp 2>&1
$out | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { throw "diskpart failed: $LASTEXITCODE" }

Start-Sleep -Seconds 2
$target = "${DriveLetter}:\"
if (-not (Test-Path $target)) { throw "Drive ${DriveLetter}: not available after format" }

Copy-Item -Path (Join-Path $SourceDir "EFI") -Destination $target -Recurse -Force
Copy-Item -Path (Join-Path $SourceDir "MOK.cer") -Destination $target -Force
Write-Host "Copied:"
Get-ChildItem -Path $target -Recurse -File | ForEach-Object { Write-Host ("  " + $_.FullName + "  " + $_.Length) }
Write-Host "DONE"
