@rem FSR4 Bridge - AMD FSR4 for Single Player Tarkov
@rem Copyright (C) 2026 matsix
@rem Licensed under the GNU General Public License version 3, WITHOUT ANY WARRANTY. See LICENSE.txt.

@echo off
REM Offline test of the FSR4 model choice in native\build\FSR4Native.dll (no game).
REM Usage: build_and_run.bat [graphics card, 0 = the fastest]. Exit code = number of failures.
setlocal
set SCRIPT_DIR=%~dp0
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
pushd "%SCRIPT_DIR%"
if not exist build\native\D3D12 mkdir build\native\D3D12
copy /y ..\..\native\build\FSR4Native.dll build\native\ >nul
copy /y ..\..\native\runtime\*.dll build\native\ >nul
copy /y ..\..\native\runtime\D3D12\D3D12Core.dll build\native\D3D12\ >nul
if exist build\ModelTest.exe del build\ModelTest.exe
cl /nologo /EHsc /O2 /openmp /std:c++17 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /Fo"build\\" /Fe"build\ModelTest.exe" ModelTest.cpp /link d3d11.lib dxgi.lib dxguid.lib >nul
if errorlevel 1 ( popd & echo [test] build FAILED & exit /b 1 )
build\ModelTest.exe "%SCRIPT_DIR%build\native" %1
set RESULT=%errorlevel%
popd
exit /b %RESULT%
