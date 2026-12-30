@echo off
chcp 65001 >nul
setlocal enabledelayedexpansion

set "ROOT_DIR=%~dp0"
if "%ROOT_DIR:~-1%"=="\" set "ROOT_DIR=%ROOT_DIR:~0,-1%"
set "SRC_DIR=%ROOT_DIR%\source"
set "BUILD_TMP=%ROOT_DIR%\_build_tmp"
set "OUT_DIR=%ROOT_DIR%\release"

set "CMAKE_EXE=D:\VS2017Portable\main\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if not exist "%CMAKE_EXE%" set "CMAKE_EXE=cmake"

echo ==================================================
echo   YG启动器 一键 Release 编译脚本
echo ==================================================
echo.

echo [1/4] 正在结束运行中的 YGLauncher 进程...
taskkill /F /IM YGLauncher.exe >nul 2>&1
taskkill /F /IM SonicLauncher.exe >nul 2>&1
taskkill /F /IM SonicPluginHost.exe >nul 2>&1
ping 127.0.0.1 -n 2 >nul

echo [2/4] 正在配置并编译 Release（主程序 + 全部插件）...
if exist "%BUILD_TMP%" rmdir /S /Q "%BUILD_TMP%"
mkdir "%BUILD_TMP%"
pushd "%BUILD_TMP%"
"%CMAKE_EXE%" -G "Visual Studio 15 2017 Win64" "%SRC_DIR%"
if errorlevel 1 (
    popd
    echo.
    echo [错误] CMake 配置失败！
    goto :cleanup_fail
)
popd

"%CMAKE_EXE%" --build "%BUILD_TMP%" --config Release
if errorlevel 1 (
    echo.
    echo [错误] 编译失败，请检查上方错误信息！
    goto :cleanup_fail
)

echo.
echo [3/4] 正在输出成品到 release\ 目录（保留 data\ 用户数据）...
if not exist "%OUT_DIR%" mkdir "%OUT_DIR%"
if not exist "%OUT_DIR%\plugins" mkdir "%OUT_DIR%\plugins"

copy /Y "%BUILD_TMP%\bin\Release\YGLauncher.exe" "%OUT_DIR%\YGLauncher.exe" >nul
if errorlevel 1 (
    echo [错误] 复制 YGLauncher.exe 失败！
    goto :cleanup_fail
)
copy /Y "%BUILD_TMP%\bin\Release\plugins\*.dll" "%OUT_DIR%\plugins\" >nul
if errorlevel 1 (
    echo [错误] 复制插件 DLL 失败！
    goto :cleanup_fail
)

echo [4/4] 正在清理编译临时文件...
if exist "%BUILD_TMP%" rmdir /S /Q "%BUILD_TMP%"

echo.
echo ==================================================
echo   编译成功！成品位置：%OUT_DIR%\YGLauncher.exe
echo ==================================================
if /I not "%~1"=="--nopause" pause
exit /b 0

:cleanup_fail
if exist "%BUILD_TMP%" rmdir /S /Q "%BUILD_TMP%"
if /I not "%~1"=="--nopause" pause
exit /b 1
