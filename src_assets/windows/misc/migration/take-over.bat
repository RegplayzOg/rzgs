@echo off
setlocal

for %%I in ("%~dp0\..") do set "NEW_DIR=%%~fI"
set "OLD_DIR=%ProgramW6432%\Apollo"

if /i "%OLD_DIR%"=="%NEW_DIR%" exit /b 0
if not exist "%OLD_DIR%\sunshine.exe" exit /b 0

net stop ApolloService

if exist "%OLD_DIR%\config\" if not exist "%NEW_DIR%\config\sunshine.conf" (
    xcopy "%OLD_DIR%\config" "%NEW_DIR%\config\" /e /i /h /y /q
    if errorlevel 1 exit /b 1
)

if exist "%OLD_DIR%\Uninstall.exe" (
    start "" /wait "%OLD_DIR%\Uninstall.exe" /S _?=%OLD_DIR%
)

exit /b 0
