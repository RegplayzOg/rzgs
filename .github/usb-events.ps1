$since = (Get-Date).AddMinutes(-20)
Get-WinEvent -FilterHashtable @{ LogName = "System"; StartTime = $since; Level = 1, 2, 3 } -ErrorAction SilentlyContinue | Select-Object -First 60 TimeCreated, ProviderName, Id, Message | Format-Table -AutoSize -Wrap
Get-WinEvent -FilterHashtable @{ LogName = "Application"; ProviderName = "Application Error", "Application Hang"; StartTime = $since } -ErrorAction SilentlyContinue | Format-List TimeCreated, Message
Get-ChildItem $env:windir\Minidump, $env:windir\LiveKernelReports -Recurse -File -ErrorAction SilentlyContinue | Format-Table FullName, Length
exit 0
