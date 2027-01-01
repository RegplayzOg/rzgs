Get-WinEvent -FilterHashtable @{ LogName = "System"; StartTime = (Get-Date).AddMinutes(-15); Level = 1, 2, 3 } -ErrorAction SilentlyContinue | Select-Object -First 40 TimeCreated, ProviderName, Id, Message | Format-Table -AutoSize -Wrap
wevtutil qe Application /q:"*[System[Provider[@Name='Application Error' or @Name='Application Hang']]]" /c:5 /rd:true /f:text
foreach ($folder in "$env:windir\Minidump", "$env:windir\LiveKernelReports") {
  if (Test-Path $folder) { Get-ChildItem $folder -Recurse -File -ErrorAction SilentlyContinue | Format-Table FullName, Length }
}
exit 0
