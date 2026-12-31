@echo off
setlocal
set "exe=%~dp0..\local\python\python.exe"
set "options=-B -I -u -X utf8"
if exist "%exe%" (
    "%exe%" -B -I -c "import tomllib" >nul 2>&1
    if not errorlevel 1 goto run
)
py -3 -B -I -c "import tomllib" >nul 2>&1
if not errorlevel 1 (
    set "exe=py"
    set "options=-3 %options%"
    goto run
)
for %%P in (python.exe) do set "exe=%%~$PATH:P"
if not defined exe goto missing
if /i "%exe%"=="%LOCALAPPDATA%\Microsoft\WindowsApps\python.exe" goto missing
"%exe%" -B -I -c "import tomllib" >nul 2>&1
if errorlevel 1 goto missing

:run
"%exe%" %options% %*
exit /b %errorlevel%

:missing
echo Python 3.11+ required. See README.md. 1>&2
exit /b 1
