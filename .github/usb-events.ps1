Get-WinEvent -FilterHashtable @{ LogName = "System"; StartTime = (Get-Date).AddMinutes(-15); Level = 1, 2, 3 } -ErrorAction SilentlyContinue | Select-Object -First 40 TimeCreated, ProviderName, Id, Message | Format-Table -AutoSize -Wrap
wevtutil qe Application /q:"*[System[(EventID=1000 or EventID=1002)]]" /c:5 /rd:true /f:text
Get-ChildItem $env:windir\Minidump, $env:windir\LiveKernelReports -Recurse -File -ErrorAction SilentlyContinue | Format-Table FullName, Length
exit 0
