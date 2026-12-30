@echo off
chcp 65001 >nul
setlocal EnableExtensions EnableDelayedExpansion
set "PYTHONUTF8=1"
title ESP32-S3 智能音箱与水平仪 - 一键刷机与串口监视

set "ROOT_DIR=%~dp0"
if "%ROOT_DIR:~-1%"=="\" set "ROOT_DIR=%ROOT_DIR:~0,-1%"

echo ============================================================
echo   ESP32-S3 智能音箱 ^& 三皮肤水平仪 - 一键刷机与串口监视
echo ============================================================
echo.

rem ---- 1. 自动查找带 esptool + pyserial 的 Python ----
set "PY="

if defined IDF_PYTHON_ENV_PATH (
    if exist "%IDF_PYTHON_ENV_PATH%\Scripts\python.exe" (
        "%IDF_PYTHON_ENV_PATH%\Scripts\python.exe" -c "import esptool, serial" >nul 2>&1
        if not errorlevel 1 set "PY=%IDF_PYTHON_ENV_PATH%\Scripts\python.exe"
    )
)

if not defined PY (
    where python >nul 2>&1
    if not errorlevel 1 (
        python -c "import esptool, serial" >nul 2>&1
        if not errorlevel 1 set "PY=python"
    )
)

if not defined PY (
    for %%B in ("D:\Espressif\python_env" "C:\Espressif\python_env" "E:\Espressif\python_env" "%USERPROFILE%\.espressif\python_env") do (
        if not defined PY if exist "%%~B" (
            for /d %%D in ("%%~B\*") do (
                if not defined PY if exist "%%~D\Scripts\python.exe" (
                    "%%~D\Scripts\python.exe" -c "import esptool, serial" >nul 2>&1
                    if not errorlevel 1 set "PY=%%~D\Scripts\python.exe"
                )
            )
        )
    )
)

if not defined PY (
    echo [错误] 未找到包含 esptool 和 pyserial 的 Python 环境！
    echo.
    echo 请选择以下任一方式后重试：
    echo   1. 打开 "ESP-IDF PowerShell / CMD" 后再运行本脚本；
    echo   2. 在系统 Python 中执行: pip install esptool pyserial
    echo.
    pause
    exit /b 1
)

echo [环境] Python: %PY%

rem ---- 2. 解析命令行参数: flash_and_monitor.bat [COMx] [prebuilt|build|monitor] ----
set "PORT=%~1"
set "MODE=%~2"
set "BAUD_FLASH=460800"
set "BAUD_MON=115200"

rem ---- 3. 自动扫描当前串口并智能推荐 USB 串口 ----
echo.
echo [串口] 正在检测已连接的串口设备...
set "AUTO_PORT="
"%PY%" -c "import serial.tools.list_ports as lp; ports=list(lp.comports()); [print(f'  - {p.device}: {p.description}') for p in ports] if ports else print('  (未检测到任何串口)')"

set "PORT_TMP=%TEMP%\s3_dmr_port_%RANDOM%.tmp"
"%PY%" -c "import serial.tools.list_ports as lp; bad=('active management','amt','sol','bluetooth'); good=('ch34','cp210','ftdi','usb','uart','jtag','silicon labs','prolific','espressif','serial'); ps=list(lp.comports()); usb=[p.device for p in ps if any(k in (p.description or '').lower() for k in good) and not any(b in (p.description or '').lower() for b in bad)]; print(usb[0] if usb else '')" > "%PORT_TMP%" 2>nul
if exist "%PORT_TMP%" (
    set /p AUTO_PORT=<"%PORT_TMP%"
    del /q "%PORT_TMP%" >nul 2>&1
)

if /i "%PORT%"=="--check" goto :CHECK_ONLY

if defined PORT goto :PORT_READY

if defined AUTO_PORT (
    set "DEFAULT_PORT=%AUTO_PORT%"
    echo [推荐] 检测到 USB 串口: %DEFAULT_PORT%
) else (
    set "DEFAULT_PORT=COM4"
    echo [提示] 未检测到 ESP32 USB 串口，请确认数据线已插好且已安装 CH340/CH343 驱动。
)

echo.
set /p "USER_PORT=请输入串口号 (例如 COM4 或 4，直接回车使用 %DEFAULT_PORT%): "
if "%USER_PORT%"=="" (
    set "PORT=%DEFAULT_PORT%"
) else (
    set "PORT=%USER_PORT%"
)

:PORT_READY
rem 若用户只输入了数字（如 4），自动补全为 COM4
echo %PORT%| findstr /r "^[0-9][0-9]*$" >nul
if not errorlevel 1 set "PORT=COM%PORT%"
set "PORT=%PORT: =%"

rem ---- 4. 选择固件目录 (prebuilt / build / 仅监视) ----
if defined MODE goto :MODE_READY

if exist "%ROOT_DIR%\build\flash_args" if exist "%ROOT_DIR%\prebuilt\flash_args" (
    echo.
    echo 请选择操作模式:
    echo   [1] 刷写预编译固件 prebuilt 并监视 ^(回车默认^)
    echo   [2] 刷写本地自编译 build 固件并监视
    echo   [3] 跳过刷机，仅打开串口监视
    set /p "SEL=请输入选项 [1]: "
    if "!SEL!"=="2" (
        set "MODE=build"
    ) else if "!SEL!"=="3" (
        set "MODE=monitor"
    ) else (
        set "MODE=prebuilt"
    )
    goto :MODE_READY
)

if exist "%ROOT_DIR%\prebuilt\flash_args" (
    set "MODE=prebuilt"
    goto :MODE_READY
)

if exist "%ROOT_DIR%\build\flash_args" (
    set "MODE=build"
    goto :MODE_READY
)

echo [错误] 未找到 prebuilt\flash_args 或 build\flash_args，无法烧录！
pause
exit /b 1

:MODE_READY
if /i "%MODE%"=="monitor" goto :START_MONITOR

if /i "%MODE%"=="build" (
    set "FLASH_DIR=%ROOT_DIR%\build"
) else (
    set "FLASH_DIR=%ROOT_DIR%\prebuilt"
)

if not exist "%FLASH_DIR%\flash_args" (
    echo [错误] 找不到烧录参数文件: %FLASH_DIR%\flash_args
    pause
    exit /b 1
)

rem ---- 5. 执行完整刷机 (Bootloader + 分区表 + App + 语音模型) ----
echo.
echo ============================================================
echo   正在向 %PORT% 烧录完整固件 ^(%FLASH_DIR%^)
echo   波特率: %BAUD_FLASH%   ^|   包含: Bootloader / 分区表 / 程序 / 小爱模型
echo ============================================================
echo.

pushd "%FLASH_DIR%"
"%PY%" -m esptool --chip esp32s3 -p %PORT% -b %BAUD_FLASH% --before default_reset --after hard_reset write_flash "@flash_args"
set "FLASH_ERR=%errorlevel%"
popd

if not "%FLASH_ERR%"=="0" (
    echo.
    echo [烧录失败] 错误码: %FLASH_ERR%
    echo 排查建议:
    echo   1. 确认 %PORT% 端口号正确，且没有被其他串口助手/监视器占用；
    echo   2. 按住板载 BOOT 键不放 -^> 短按一下 RESET -^> 重新运行本脚本，开始写入后松开 BOOT；
    echo   3. 更换带数据传输功能的 USB-C 线缆。
    echo.
    pause
    exit /b %FLASH_ERR%
)

echo.
echo [成功] 固件烧录并校验完成！即将启动串口监视器...
timeout /t 1 /nobreak >nul

rem ---- 6. 启动串口监视器 ----
:START_MONITOR
echo.
echo ============================================================
echo   串口监视器已启动 ^(%PORT% @ %BAUD_MON% bps^)
echo   退出监视: 按 Ctrl+]    ^|    复位开发板: Ctrl+T 后按 Ctrl+R
echo ============================================================
echo.

"%PY%" -c "import esp_idf_monitor" >nul 2>&1
if not errorlevel 1 (
    if /i "%MODE%"=="build" if exist "%ROOT_DIR%\build\s3_dmr.elf" (
        "%PY%" -m esp_idf_monitor -p %PORT% -b %BAUD_MON% "%ROOT_DIR%\build\s3_dmr.elf"
        goto :DONE
    )
    "%PY%" -m esp_idf_monitor -p %PORT% -b %BAUD_MON% --disable-address-decoding
    goto :DONE
)

rem 若未安装 esp_idf_monitor，自动回退到 pyserial miniterm
echo [提示] 未检测到 esp_idf_monitor，使用 pyserial miniterm 监视 ^(按 Ctrl+] 退出^)...
"%PY%" -m serial.tools.miniterm %PORT% %BAUD_MON% --encoding utf-8 --raw

:DONE
echo.
echo 串口监视已结束。
pause
exit /b 0

:CHECK_ONLY
echo [自检] 脚本语法、Python环境与串口扫描均通过！
echo [自检] 推荐USB串口: "%AUTO_PORT%" (空表示未插ESP32，已过滤主板AMT/蓝牙串口)
echo [自检] 工程根目录: %ROOT_DIR%
"%PY%" -c "import esptool, serial; print('[自检] esptool:', esptool.__version__, '| pyserial:', serial.__version__)"
"%PY%" -c "import esp_idf_monitor; print('[自检] esp_idf_monitor: OK')" 2>nul
exit /b 0
