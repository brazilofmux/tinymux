@echo off
rem Copy the binaries of a finished Release build to mux\game\bin of THIS
rem clone, and sign them and graft.exe there.
rem
rem   win32\dosign213.bat "passphrase" C:\path\to\graft.exe
rem
rem Run it after the build and before dowin32.sh.  Every path comes from the
rem location of this file, so it cannot touch another clone.  To use another
rem certificate, set P12 first.
setlocal DisableDelayedExpansion
if "%~2"=="" (
	echo Usage: %~nx0 "passphrase" C:\path\to\graft.exe
	exit /b 1
)
set "PW=%~1"
set "GRAFT_IN=%~f2"
for %%r in ("%~dp0..") do set "ROOT=%%~fr"
set "SRC=%ROOT%\mux\src\bin_release"
set "DST=%ROOT%\mux\game\bin"
set "TimeURL=http://timestamp.digicert.com"
if not defined P12 set "P12=C:\certs\brazilofmux.p12"

rem Check everything first: nothing is deleted unless all of it is there.
findstr /r /c:"MUX_VERSION.*2\.13\.0\." "%ROOT%\mux\src\_build.h" >nul 2>&1
if errorlevel 1 (
	echo ERROR: "%ROOT%" is not a 2.13 tree.
	exit /b 1
)
set "SIGNTOOL="
for /d %%k in ("%ProgramFiles(x86)%\Windows Kits\10\bin\10.*") do if exist "%%k\x64\signtool.exe" set "SIGNTOOL=%%k\x64\signtool.exe"
if not defined SIGNTOOL (
	echo ERROR: signtool.exe not found in the Windows Kits folder.
	exit /b 1
)
set "FILES=funcs.dll libmux.dll netmux.exe pcre2-8.dll sample.dll sqlproxy.dll sqlslave.dll sum.dll"
for %%i in (%FILES%) do if not exist "%SRC%\%%i" (
	echo ERROR: "%SRC%\%%i" not found.  Build Release x64 first.
	exit /b 1
)
for %%i in ("%P12%" "%GRAFT_IN%") do if not exist %%i (
	echo ERROR: %%i not found.
	exit /b 1
)
if /i "%GRAFT_IN%"=="%DST%\graft.exe" (
	echo ERROR: give the graft.exe from the graft build, not the copy in "%DST%".
	exit /b 1
)

echo Tree:     %ROOT%
echo signtool: %SIGNTOOL%
del /q "%DST%\*.dll" "%DST%\*.exe" 2>nul
for %%i in (%FILES%) do (
	copy /y "%SRC%\%%i" "%DST%\%%i" >nul
	if errorlevel 1 exit /b 1
)
copy /y "%GRAFT_IN%" "%DST%\graft.exe" >nul
if errorlevel 1 exit /b 1

call :sign funcs.dll "Funcs Module" || exit /b 1
call :sign libmux.dll "Module Support for TinyMUX" || exit /b 1
call :sign netmux.exe "TinyMUX Server" || exit /b 1
call :sign pcre2-8.dll "PCRE2 Regular Expression Library" || exit /b 1
call :sign sample.dll "Sample Module" || exit /b 1
call :sign sqlproxy.dll "SQL Connector Proxy/Stub" || exit /b 1
call :sign sqlslave.dll "SQL Connector" || exit /b 1
call :sign sum.dll "Sum Module" || exit /b 1
call :sign graft.exe "graft Patch Tool" || exit /b 1
echo All 9 files are signed, in "%DST%".
exit /b 0

:sign
"%SIGNTOOL%" sign /q /fd sha512 /td sha512 /f "%P12%" /p "%PW%" /tr %TimeURL% /d %2 /du "http://www.tinymux.org" "%DST%\%1"
if errorlevel 1 (
	echo ERROR: could not sign %1.  Do not package these files.
	exit /b 1
)
echo Signed %1
exit /b 0
