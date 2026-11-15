@echo off
rem OpenFG on the FSR FG swapchain of a Vulkan game ([FrameGen] OpenFGVulkan): builds tests\vulkan_openfg_smoke.cpp,
rem stages it with the built OptiScaler.dll, OpenFgRuntime.dll and its openfg\ folder, amd_fidelityfx_vk.dll and
rem nvngx_dlssg.dll, runs it with the key on and with it off (FG Input upscaler, FG Output OpenFG, FSR 2.2 on Vulkan),
rem each a window for 2 x <seconds> with a resize between. Not part of the release set: it needs an RX 9000 and opens
rem a window. GPU load is the upscaler and FG at 1280x720 / 1600x900, vsync on.
rem   tools\test-vulkan-openfg.cmd <runtime stage folder> <folder with amd_fidelityfx_vk.dll> <nvngx_dlssg.dll> [seconds]
setlocal EnableDelayedExpansion
cd /d "%~dp0.."
if "%~3"=="" goto usage
set "SECONDS=%~4"
if not defined SECONDS set "SECONDS=20"
set "OUT=exports\vulkan-openfg"
set "DLL=exports\release-local\OptiScaler.dll"
if not exist "%OUT%" mkdir "%OUT%"
where cl >nul 2>nul && goto compile
if not defined VS_ROOT for /f "usebackq delims=" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_ROOT=%%I"
set "VSINSTALLDIR=%VS_ROOT%\"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>nul || exit /b 1
:compile
cl /nologo /std:c++20 /EHsc /O2 /W3 /utf-8 /Iexternal\vulkan\include /Iexternal\nvngx_dlss_sdk tests\vulkan_openfg_smoke.cpp /Fe"%OUT%\vulkan_openfg_smoke.exe" /Fo"%OUT%\vulkan_openfg_smoke.obj" /link OptiScaler\library\vulkan\vulkan-1.lib user32.lib
if not %errorlevel%==0 exit /b 1
set "FAILED=0"
for %%M in (off on) do (
  set "DIR=%OUT%\%%M"
  if not exist "!DIR!" mkdir "!DIR!"
  del /q "!DIR!\*.log" 2>nul
  copy /y "%DLL%" "!DIR!\OptiScaler.dll" >nul || exit /b 1
  copy /y "%OUT%\vulkan_openfg_smoke.exe" "!DIR!\" >nul || exit /b 1
  copy /y "%~1\OpenFgRuntime.dll" "!DIR!\" >nul || exit /b 1
  xcopy /e /i /y /d /q "%~1\openfg" "!DIR!\openfg" >nul || exit /b 1
  copy /y "%~2\amd_fidelityfx_vk.dll" "!DIR!\" >nul || exit /b 1
  copy /y "%~3" "!DIR!\nvngx_dlssg.dll" >nul || exit /b 1
  set "KEY=false"
  if "%%M"=="on" set "KEY=true"
  (
    echo [Upscalers]
    echo VulkanUpscaler=fsr22
    echo [FrameGen]
    echo FGInput=upscaler
    echo FGOutput=openfg
    echo OpenFGVulkan=!KEY!
    echo [Log]
    echo LogToFile=true
    echo LogLevel=2
  ) > "!DIR!\OptiScaler.ini"
  powershell -NoProfile -Command "$p = Start-Process -FilePath '!DIR!\vulkan_openfg_smoke.exe' -ArgumentList '%%M','%SECONDS%' -WorkingDirectory '!DIR!' -NoNewWindow -PassThru; $null = $p.Handle; if (-not $p.WaitForExit(300000)) { $p.Kill(); Write-Output 'FAIL timeout'; exit 124 }; exit $p.ExitCode"
  set "RESULT=!errorlevel!"
  echo OpenFGVulkan=!KEY!: exit !RESULT!, log !DIR!\OptiScaler.log
  if not !RESULT!==0 set "FAILED=1"
)
if "%FAILED%"=="0" (echo ALL PASSED) else (echo SOME FAILED)
exit /b %FAILED%

:usage
echo usage: %~nx0 ^<runtime stage folder^> ^<folder with amd_fidelityfx_vk.dll^> ^<nvngx_dlssg.dll^> [seconds]
exit /b 2
