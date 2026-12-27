@echo off
rem Builds tools\dlss_shim\dlss_shim.dll with MSVC (VS 2022 Community, else any VS with the x64 C++ tools) against NVIDIA's Streamline SDK and
rem copies the shim plus NVIDIA's runtime DLLs next to the game exe. NVIDIA binaries and the SDK are NOT in the repository; get them with
rem   gh release download v2.14.16 -R NVIDIAGameWorks/Streamline -p streamline-sdk-v2.14.16.zip   (unzip into work\downloads\streamline-2.14.16\sdk)
rem Usage: sshd\tools\build_dlss_shim.bat [outdir]            (default outdir: build)
rem   env SL_SDK      Streamline SDK folder   (default work\downloads\streamline-2.14.16\sdk)
rem   env VK_INC      folder containing vulkan\vulkan.h (default work\deps\include)
rem   env SL_DEV=1    copy the unsigned DEVELOPMENT binaries (bin\x64\development: overlay, logs) instead of the signed production ones
setlocal enabledelayedexpansion
set "REPO=%~dp0..\.."
pushd "%REPO%" & set "REPO=%CD%" & popd
set "OUT=%~1"
if "%OUT%"=="" set "OUT=%REPO%\build"
if not exist "%OUT%" mkdir "%OUT%"
if "%SL_SDK%"=="" set "SL_SDK=%REPO%\work\downloads\streamline-2.14.16\sdk"
if not exist "%SL_SDK%\include\sl.h" (echo Streamline SDK not found: set SL_SDK & exit /b 1)
if "%VK_INC%"=="" set "VK_INC=%REPO%\work\deps\include"
if not exist "%VK_INC%\vulkan\vulkan.h" (echo Vulkan headers not found: set VK_INC & exit /b 1)

set "VSW=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSW%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if "%VSDIR%"=="" (echo No Visual Studio with the x64 C++ tools found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

set "BLD=%REPO%\work\dlss_shim_obj"
if not exist "%BLD%" mkdir "%BLD%"
cl /nologo /LD /EHsc /std:c++17 /O2 /MD /W3 /DUNICODE /D_UNICODE /I"%REPO%\tools\dlss_shim" /I"%SL_SDK%\include" /I"%VK_INC%" ^
   "%REPO%\tools\dlss_shim\dlss_shim.cpp" /Fo"%BLD%\\" /Fd"%BLD%\\" ^
   /link /OUT:"%OUT%\dlss_shim.dll" /IMPLIB:"%BLD%\dlss_shim.lib" "%SL_SDK%\lib\x64\sl.interposer.lib" delayimp.lib wintrust.lib crypt32.lib user32.lib ^
   /DELAYLOAD:sl.interposer.dll || exit /b 1

set "BIN=%SL_SDK%\bin\x64"
if "%SL_DEV%"=="1" set "BIN=%SL_SDK%\bin\x64\development"
for %%f in (sl.interposer.dll sl.common.dll sl.dlss.dll sl.dlss_g.dll sl.reflex.dll sl.pcl.dll nvngx_dlss.dll nvngx_dlssg.dll NvLowLatencyVk.dll) do (
    if exist "%BIN%\%%f" copy /y "%BIN%\%%f" "%OUT%\" >nul
)
echo dlss_shim.dll + NVIDIA runtime DLLs copied to %OUT%
exit /b 0
