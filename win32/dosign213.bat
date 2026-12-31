Rem @Echo Off
del *.dll
del *.exe
set TimeURL=http://timestamp.digicert.com
set P12=c:\certs\brazilofmux.p12
echo %1%
for %%i in (funcs.dll libmux.dll netmux.exe sample.dll sqlproxy.dll sqlslave.dll sum.dll) do (
	copy /y ..\..\src\bin_release\%%i %%i
)
copy /y ..\..\src\pcre2\Release\pcre2-8.dll pcre2-8.dll
Rem Auto-detect the latest VC++ redist folder so a Visual Studio update
Rem (which bumps the 14.xx.xxxxx version) does not silently break the copy.
set "VCREDIST_BASE=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Redist\MSVC"
set "VCREDIST="
for /d %%v in ("%VCREDIST_BASE%\14.*") do set "VCREDIST=%%v\x64\Microsoft.VC145.CRT"
if not defined VCREDIST (
	echo ERROR: No VC++ redist 14.* folder found under "%VCREDIST_BASE%"
	exit /b 1
)
echo Using VC++ redist: %VCREDIST%
for %%d in (msvcp140.dll vcruntime140.dll vcruntime140_1.dll) do (
	copy /y "%VCREDIST%\%%d" %%d
	if not exist %%d (
		echo ERROR: Failed to copy %%d from "%VCREDIST%"
		exit /b 1
	)
)
signtool.exe sign /fd sha512 /td sha512 /f %P12% /p %1 /tr %TimeURL% /v /d "Funcs Module" /du "http://www.tinymux.org" funcs.dll
signtool.exe sign /fd sha512 /td sha512 /f %P12% /p %1 /tr %TimeURL% /v /d "Module Support for TinyMUX" /du "http://www.tinymux.org" libmux.dll
signtool.exe sign /fd sha512 /td sha512 /f %P12% /p %1 /tr %TimeURL% /v /d "TinyMUX Server" /du "http://www.tinymux.org" netmux.exe
signtool.exe sign /fd sha512 /td sha512 /f %P12% /p %1 /tr %TimeURL% /v /d "PCRE2 Regular Expression Library" /du "http://www.tinymux.org" pcre2-8.dll
signtool.exe sign /fd sha512 /td sha512 /f %P12% /p %1 /tr %TimeURL% /v /d "Sample Module" /du "http://www.tinymux.org" sample.dll
signtool.exe sign /fd sha512 /td sha512 /f %P12% /p %1 /tr %TimeURL% /v /d "SQL Connector Proxy/Stub" /du "http://www.tinymux.org" sqlproxy.dll
signtool.exe sign /fd sha512 /td sha512 /f %P12% /p %1 /tr %TimeURL% /v /d "SQL Connector" /du "http://www.tinymux.org" sqlslave.dll
signtool.exe sign /fd sha512 /td sha512 /f %P12% /p %1 /tr %TimeURL% /v /d "Sum Module" /du "http://www.tinymux.org" sum.dll
