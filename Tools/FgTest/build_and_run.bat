@rem FSR4 Bridge - AMD FSR4 for Single Player Tarkov
@rem Copyright (C) 2026 matsix
@rem Licensed under the GNU General Public License version 3, WITHOUT ANY WARRANTY. See LICENSE.txt.

@echo off
REM Offline test of frame generation in native\build\FSR4Native.dll (no game): a Unity-like D3D11 window on this
REM machine's GPU, with the D3D11 debug layer when it is installed. Exit code = number of failures.
setlocal
set SCRIPT_DIR=%~dp0
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
pushd "%SCRIPT_DIR%"
if not exist build\native\D3D12 mkdir build\native\D3D12
copy /y ..\..\native\build\FSR4Native.dll build\native\ >nul
copy /y ..\..\native\runtime\*.dll build\native\ >nul
copy /y ..\..\native\runtime\D3D12\D3D12Core.dll build\native\D3D12\ >nul
cl /nologo /EHsc /O2 /std:c++17 /DUNICODE /D_UNICODE /Fo"build\\" /Fe"build\FgTest.exe" FgTest.cpp /link d3d11.lib dxgi.lib user32.lib gdi32.lib dxguid.lib >nul
if errorlevel 1 ( popd & echo [test] build FAILED & exit /b 1 )
build\FgTest.exe "%SCRIPT_DIR%build\native"
set RESULT=%errorlevel%
REM The same with frame generation off at the game's start
build\FgTest.exe "%SCRIPT_DIR%build\native" off
set /a RESULT+=%errorlevel%
REM And with a frame generation DLL that is not AMD's: switching on must fail without harm
xcopy /y /e /i /q build\native build\native_broken >nul
copy /y %SystemRoot%\System32\version.dll build\native_broken\amd_fidelityfx_framegeneration_dx12.dll >nul
build\FgTest.exe "%SCRIPT_DIR%build\native_broken" broken
set /a RESULT+=%errorlevel%
popd
exit /b %RESULT%
