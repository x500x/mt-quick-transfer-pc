@echo off
setlocal
chcp 65001 >nul
set "VSLANG=1033"
set "VS_VCVARS=D:\vs\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VS_VCVARS%" (
    for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath 2^>nul`) do (
        set "VS_VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
    )
)
if exist "%VS_VCVARS%" call "%VS_VCVARS%" >nul

if exist "%~dp0build\CMakeCache.txt" (
    findstr /C:"CMAKE_GENERATOR:INTERNAL=Ninja" "%~dp0build\CMakeCache.txt" >nul 2>&1
    if errorlevel 1 rmdir /s /q "%~dp0build"
)

cmake -S "%~dp0." -B "%~dp0build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl
if %ERRORLEVEL% neq 0 exit /b %ERRORLEVEL%
cmake --build "%~dp0build" --parallel %*
if %ERRORLEVEL% neq 0 exit /b %ERRORLEVEL%
echo.
echo Build succeeded:
echo   %~dp0build\Release\MTQuickTransfer.exe
echo   %~dp0build\Release\MTQuickTransferShellExt.dll
endlocal
