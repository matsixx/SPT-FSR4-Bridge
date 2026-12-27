@rem FSR4 Bridge - AMD FSR4 for Single Player Tarkov
@rem Copyright (C) 2026 matsix
@rem Licensed under the GNU General Public License version 3, WITHOUT ANY WARRANTY. See LICENSE.txt.

@echo off
REM Asks AMD's FSR loader (native\runtime) which inputs each FSR version takes and how much video memory a context
REM needs by size. Makes one tiny FSR4 context; safe to run while the game is running.
setlocal
set SCRIPT_DIR=%~dp0
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
pushd "%SCRIPT_DIR%"
if not exist build mkdir build
cl /nologo /EHsc /O2 /std:c++17 /DUNICODE /D_UNICODE /I"..\..\native" /Fo"build\\" /Fe"build\FfxProbe.exe" FfxProbe.cpp /link d3d12.lib dxgi.lib dxguid.lib >nul
if errorlevel 1 ( popd & echo [probe] build FAILED & exit /b 1 )
build\FfxProbe.exe "%SCRIPT_DIR%..\..\native\runtime"
popd
