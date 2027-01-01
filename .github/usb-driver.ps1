$ErrorActionPreference = "Stop"
$version = "0.9.8.1"
$wanted = "38cad6d4432b52d5bb9409d9ad03b72fdffc4ada4cd3a48fbeca1a2752a8518a"
$setup = "$env:RUNNER_TEMP\USBip-$version-x64.exe"
$log = "$env:RUNNER_TEMP\usbip-setup.log"
$tool = "$env:ProgramFiles\USBip\usbip.exe"
$from = Get-Date

function Show([string] $title, [scriptblock] $what) {
  Write-Host "::group::$title"
  try { & $what | Out-Host } catch { Write-Host "$title`: $_" }
  Write-Host "::endgroup::"
}

Get-CimInstance Win32_OperatingSystem | Format-List Caption, Version, BuildNumber | Out-Host
Show "Secure boot and signing options" {
  try { "Secure boot: $(Confirm-SecureBootUEFI)" } catch { "Secure boot: $_" }
  bcdedit /enum "{current}"
}

Invoke-WebRequest "https://github.com/vadimgrn/usbip-win2/releases/download/v.$version/USBip-$version-x64.exe" -OutFile $setup
$found = (Get-FileHash $setup -Algorithm SHA256).Hash
if ($found -ne $wanted) { throw "The USB driver installer is not the expected one" }

$run = Start-Process $setup -PassThru -ArgumentList "/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART", "/SP-", "/COMPONENTS=main,client", "/TASKS=vcredist", "/LOG=$log"
if (-not $run.WaitForExit(240000)) {
  Write-Host "The installer did not finish in 4 minutes"
  Show "Programs" { Get-CimInstance Win32_Process | Where-Object { $_.Name -match "usbip|pnputil|devnode|redist|rundll|drvinst" } | Format-Table ProcessId, Name, CommandLine -AutoSize -Wrap }
  $run.Kill($true)
}
Write-Host "Installer code: $($run.ExitCode), $([int]((Get-Date) - $from).TotalSeconds) s"

Show "Installer log" { Get-Content $log | Select-String "pnputil|devnode|driver|error|fail|exit code|reboot|restart|published|signature|signed" | Select-Object -Last 80 }
Show "Driver packages" { pnputil /enum-drivers | Out-String -Stream | Select-String -Context 2, 8 "usbip2_" }
Show "Devices" { pnputil /enum-devices /class USB }
Show "Controller" { Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.Service -match "usbip" -or $_.InstanceId -match "USBIP|^ROOT\\USB" -or $_.HardwareID -match "USBIP" } | Format-List FriendlyName, InstanceId, Status, Problem, ProblemDescription, Service }
Show "Services" { foreach ($name in "usbip2_ude", "usbip2_filter") { sc.exe query $name } }
Show "Signatures" { Get-ChildItem "$env:windir\System32\drivers\usbip2*", "$env:windir\System32\DriverStore\FileRepository\usbip2*\*" -Include *.sys, *.cat -Recurse -ErrorAction SilentlyContinue | Get-AuthenticodeSignature | Format-List Path, Status, StatusMessage, @{ n = "Signer"; e = { $_.SignerCertificate.Subject } } }
Show "Code integrity" { Get-WinEvent -FilterHashtable @{ LogName = "Microsoft-Windows-CodeIntegrity/Operational"; StartTime = $from } -ErrorAction SilentlyContinue | Select-Object -First 30 TimeCreated, Id, LevelDisplayName, Message | Format-List }
Show "System log" { Get-WinEvent -FilterHashtable @{ LogName = "System"; StartTime = $from; Level = 1, 2, 3 } -ErrorAction SilentlyContinue | Select-Object -First 30 TimeCreated, ProviderName, Id, Message | Format-List }
Show "Driver setup log" {
  $all = Get-Content "$env:windir\INF\setupapi.dev.log"
  $at = ($all | Select-String "usbip2_" | Select-Object -First 1).LineNumber
  $all | Select-Object -Skip ([Math]::Max(0, $at - 5)) | Select-String "^!|usbip2_|reboot|restart|Exit status|>>>" | Select-Object -First 200
}

if (-not (Test-Path $tool)) { throw "usbip.exe is not installed" }
& $tool --version
Write-Host "--- usbip.exe port"
& $tool port
$code = $LASTEXITCODE
Write-Host "--- exit code $code"
$running = (Get-Service usbip2_ude -ErrorAction SilentlyContinue).Status
Write-Host "usbip2_ude: $running"
if ($code -ne 0 -or $running -ne "Running") { throw "The USB driver does not run here" }
Write-Host "The USB driver runs here"
