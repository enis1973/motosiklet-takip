<#
  send-utc-time.ps1

  Sends the laptop's CURRENT UTC to the HTTPS-test firmware over the ESP32 USB
  console, using the ONE fixed message the firmware accepts:

      TIME:<epoch>            (epoch = seconds since 1970, UTC)

  Behaviour (all bounded):
    * CHECKS the Windows time-sync state first. If it cannot be verified, the
      script reports that clearly and STOPS (it never sends an unverified clock).
    * Waits (bounded) for the firmware's "TIME_REQUEST" token on the serial port.
    * Sends the computed UTC epoch ONCE, in the fixed format.
    * Streams the firmware output to the console, then CLOSES the port.

  The script never sends coordinates or device identifiers.

  Example:
      powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\send-utc-time.ps1
      powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\send-utc-time.ps1 -PortName COM5
#>

[CmdletBinding()]
param(
  [string]$PortName       = 'COM5',
  [int]$BaudRate          = 115200,
  [int]$WaitForRequestSec = 60,
  [int]$StreamOutputSec   = 120
)

$ErrorActionPreference = 'Stop'

function Stop-WithMessage([string]$message) {
  Write-Host $message -ForegroundColor Red
  exit 1
}

# ---------------------------------------------------------------------------
# 1) Windows time-sync check. Do NOT send an unverified clock.
# ---------------------------------------------------------------------------
try {
  $svc = Get-Service -Name 'W32Time' -ErrorAction Stop
  if ($svc.Status -ne 'Running') {
    Stop-WithMessage "DURDURULDU: Windows 'W32Time' zaman servisi calismiyor (durum: $($svc.Status))."
  }
} catch {
  Stop-WithMessage "DURDURULDU: 'W32Time' servisi durumu okunamadi ($($_.Exception.Message))."
}

$status = ''
try {
  $status = (& w32tm /query /status 2>&1 | Out-String)
} catch {
  $status = ''
}
if ([string]::IsNullOrWhiteSpace($status)) {
  Stop-WithMessage "DURDURULDU: 'w32tm /query /status' calismadi; saat esitleme durumu dogrulanamadi."
}

$lines    = $status -split "`r?`n"
$srcLine  = ($lines | Where-Object { $_ -match '^\s*(Source|Kaynak)\s*:' }) -join ' '
$syncLine = ($lines | Where-Object { $_ -match 'Last Successful Sync Time|Son Basarili|Son Ba' }) -join ' '

if ($srcLine -match 'Local CMOS Clock|Free-running System Clock|Yerel CMOS') {
  Stop-WithMessage "DURDURULDU: Yerel saat isletim sistemi donanim saatine dayaniyor (esitlenmemis): $srcLine"
}
if ([string]::IsNullOrWhiteSpace($syncLine)) {
  Stop-WithMessage "DURDURULDU: 'Son basarili esitleme zamani' yok; saat dogrulanamadi."
}

$now = [DateTimeOffset]::UtcNow
if ($now.Year -lt 2024 -or $now.Year -ge 2100) {
  Stop-WithMessage "DURDURULDU: Yerel saat makul degil ($($now.ToString('u')))."
}
$epoch = [int64]$now.ToUnixTimeSeconds()

Write-Host "Windows saat esitleme  : $srcLine"
Write-Host "Son basarili esitleme  : $syncLine"
Write-Host ("Gonderilecek UTC epoch : {0}  ({1})" -f $epoch, $now.ToString('u'))
Write-Host ""

# ---------------------------------------------------------------------------
# 2) Wait for the firmware's request, send the fixed message ONCE, stream output.
# ---------------------------------------------------------------------------
$port = New-Object System.IO.Ports.SerialPort $PortName, $BaudRate, 'None', 8, 'One'
$port.Handshake   = 'None'
$port.DtrEnable   = $false
$port.RtsEnable   = $false
$port.ReadTimeout = 200
$port.NewLine     = "`n"

$buffer = ''
try {
  $port.Open()
  Write-Host "$PortName acildi; firmware'in TIME_REQUEST mesaji bekleniyor (en fazla $WaitForRequestSec s)..."

  $deadline = (Get-Date).AddSeconds($WaitForRequestSec)
  $found = $false
  while ((Get-Date) -lt $deadline) {
    $chunk = $port.ReadExisting()
    if ($chunk.Length -gt 0) {
      Write-Host -NoNewline $chunk
      $buffer += $chunk
      if ($buffer.Length -gt 4096) { $buffer = $buffer.Substring($buffer.Length - 4096) }
      if ($buffer -match 'TIME_REQUEST') { $found = $true; break }
    } else {
      Start-Sleep -Milliseconds 50
    }
  }

  if (-not $found) {
    Stop-WithMessage "DURDURULDU: Firmware'den 'TIME_REQUEST' gorulmedi; hicbir sey gonderilmedi."
  }

  $message = 'TIME:' + $epoch + "`n"
  $port.Write($message)
  Write-Host ""
  Write-Host ("--> gonderildi: TIME:{0}" -f $epoch) -ForegroundColor Green

  $streamEnd = (Get-Date).AddSeconds($StreamOutputSec)
  while ((Get-Date) -lt $streamEnd) {
    $chunk = $port.ReadExisting()
    if ($chunk.Length -gt 0) {
      Write-Host -NoNewline $chunk
    } else {
      Start-Sleep -Milliseconds 100
    }
  }
} finally {
  if ($port.IsOpen) { $port.Close() }
  $port.Dispose()
  Write-Host ""
  Write-Host "[seri port kapatildi]"
}
