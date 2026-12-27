@echo off
rem Usage: build.cmd <Visual Studio path> <output directory> [test]
setlocal
call "%~1\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist "%~2" mkdir "%~2" || exit /b 1
cd /d "%~dp0"
set FLAGS=/nologo /std:c++20 /EHsc /W4 /wd4458 /wd4324 /WX /O2 /MT /guard:cf /DUNICODE /D_UNICODE /DNOMINMAX
cl %FLAGS% camera_source.cpp camera_host.cpp /LD /Fo"%~2\\" /Fe"%~2\vibepollo_camera.dll" /link /DEF:camera.def /guard:cf mfplat.lib mf.lib mfuuid.lib strmiids.lib wmcodecdspuuid.lib ole32.lib advapi32.lib runtimeobject.lib || exit /b 1
if /i not "%~3"=="test" exit /b 0
cl %FLAGS% test_client_camera.cpp /Fo"%~2\\" /Fe"%~2\test_client_camera.exe" /link mfplat.lib mf.lib mfuuid.lib mfreadwrite.lib strmiids.lib wmcodecdspuuid.lib ole32.lib oleaut32.lib || exit /b 1
cd /d "%~2"
.\test_client_camera.exe
