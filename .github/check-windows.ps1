param([string]$Setup, [string]$Apollo)
$ErrorActionPreference = "Stop"
$old = "C:\Program Files\Apollo"
$new = "C:\Program Files\rzgs"

function Install-Quietly([string]$file, [string]$wanted) {
  $process = Start-Process (Resolve-Path $file) -ArgumentList "/S" -PassThru
  $clock = [Diagnostics.Stopwatch]::StartNew()
  while (-not $process.HasExited -and $clock.Elapsed.TotalSeconds -lt 180) { Start-Sleep 2 }
  Write-Output "$file ended: $($process.HasExited) code: $($process.ExitCode) after $([int]$clock.Elapsed.TotalSeconds) s"
  if (-not $process.HasExited) {
    Get-CimInstance Win32_Process | Where-Object { $_.ParentProcessId -eq $process.Id } | Select-Object Name, CommandLine | Format-List
    throw "$file hangs"
  }
  if (-not (Test-Path $wanted)) {
    Get-ChildItem "C:\Program Files" -Directory | Select-Object -ExpandProperty Name
    throw "$wanted is missing"
  }
}

if ($Apollo) {
  Install-Quietly $Apollo "$old\sunshine.exe"
  Get-ChildItem $old | Select-Object -ExpandProperty Name
  Stop-Service ApolloService -ErrorAction SilentlyContinue
  New-Item -ItemType Directory -Force "$old\config" | Out-Null
  Set-Content "$old\config\sunshine.conf" "sunshine_name = kept"
}

Install-Quietly $Setup "$new\sunshine.exe"
foreach ($file in "rzgs.exe", "zlib1.dll", "tools\sunshinesvc.exe", "assets\web\index.html", "drivers\sudovda\SudoVDA.dll", "drivers\sudovda\nefconc.exe") {
  if (-not (Test-Path "$new\$file")) { throw "$file is missing" }
}
if ($Apollo) {
  if ((Get-Content "$new\config\sunshine.conf" -Raw) -notmatch "sunshine_name = kept") { throw "The Apollo settings were not taken over" }
  if (Test-Path "$old\sunshine.exe") { throw "Apollo is still installed" }
}

sc.exe qc ApolloService
sc.exe query ApolloService
$answer = "000"
foreach ($try in 1..30) {
  Start-Sleep 2
  $answer = curl.exe -sk -o NUL -w "%{http_code}" https://localhost:47990/
  if ($answer -match "^[234]") { break }
}
Get-Content "$new\config\sunshine.log" -Tail 30 -ErrorAction SilentlyContinue
if ($answer -notmatch "^[234]") { throw "The server does not answer" }
Write-Output "The server answers with $answer"

$app = Start-Process "$new\rzgs.exe" -PassThru -RedirectStandardError app-error.txt -RedirectStandardOutput app-output.txt
Start-Sleep 6
if ($app.HasExited) { Write-Output "The app closed with code $($app.ExitCode), which can happen without a graphics card"; Get-Content app-error.txt, app-output.txt } else { Write-Output "The app runs"; Stop-Process $app }
Get-NetFirewallRule -DisplayName rzgs | Select-Object DisplayName, Enabled, Action | Format-Table
exit 0
