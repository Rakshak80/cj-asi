@echo off
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat"
if errorlevel 1 call "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars32.bat"
cl /nologo /LD /O2 /EHsc main.cpp /Fe:CJTV.asi /link user32.lib gdi32.lib d3d9.lib ole32.lib shlwapi.lib windowscodecs.lib mfplat.lib mfreadwrite.lib mfuuid.lib
endlocal
