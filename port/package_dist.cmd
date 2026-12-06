@echo off
setlocal enabledelayedexpansion

set "BUILD_DIR=d:\Real Racing 3\port\build"
set "DIST_ROOT=d:\Real Racing 3\dist"
set "STAGE_DIR=%DIST_ROOT%\RealRacing3PC"
set "ZIP_PATH=%DIST_ROOT%\RealRacing3-PC-Port-Win64.zip"

if not exist "%BUILD_DIR%\rr3_pc.exe" (
    echo [ERROR] Missing %BUILD_DIR%\rr3_pc.exe - build first with port\build.cmd
    exit /b 1
)

if exist "%STAGE_DIR%" rmdir /s /q "%STAGE_DIR%"
if exist "%ZIP_PATH%" del /f /q "%ZIP_PATH%"
mkdir "%STAGE_DIR%"

copy /y "%BUILD_DIR%\rr3_pc.exe" "%STAGE_DIR%\" >nul
copy /y "%BUILD_DIR%\SDL2.dll" "%STAGE_DIR%\" >nul
copy /y "%BUILD_DIR%\libEGL.dll" "%STAGE_DIR%\" >nul
copy /y "%BUILD_DIR%\libGLESv2.dll" "%STAGE_DIR%\" >nul
copy /y "%BUILD_DIR%\d3dcompiler_47.dll" "%STAGE_DIR%\" >nul
copy /y "d:\Real Racing 3\port\README_DIST.txt" "%STAGE_DIR%\README.txt" >nul

> "%STAGE_DIR%\rr3_pc.ini" (
    echo [display]
    echo # window_mode: windowed ^| borderless ^| fullscreen
    echo window_mode=windowed
    echo # 0 = auto-detect best size fitting your monitor without overflowing
    echo width=0
    echo height=0
    echo vsync=true
    echo fps_cap=0
    echo unlock_menu_fps=true
    echo show_fps_overlay=false
    echo.
    echo [graphics]
    echo # quality_preset: low ^| medium ^| high ^| ultra
    echo quality_preset=ultra
    echo render_scale=1.0
    echo anisotropy=16
    echo msaa_samples=0
    echo extended_draw_distance=false
    echo camera_fov=90
    echo # aa_mode: off ^| fxaa ^| smaa
    echo aa_mode=off
    echo fxaa=false
    echo # scaling_filter: bilinear ^| bicubic ^| lanczos ^| fsr ^| nearest
    echo scaling_filter=bilinear
    echo # texture_upscale: off ^| sharpen ^| 2x_crisp ^| 2x_smooth
    echo texture_upscale=off
    echo sharpen=0
    echo gamma=1.0
    echo contrast=1.0
    echo vibrance=0
    echo # tonemap: off ^| aces ^| filmic
    echo tonemap=off
    echo.
    echo [logging]
    echo # verbose_logs: true opens a live console window with detailed engine/JNI/GLES logs
    echo verbose_logs=false
    echo.
    echo [input]
    echo android_tv_mode=false
    echo steer_ramp_rate=4.5
    echo steer_return_rate=7.0
    echo smooth_pedals=false
    echo show_input_telemetry=false
    echo pad_throttle=RT
    echo pad_throttle_2=A
    echo pad_brake=LT
    echo pad_brake_2=X
    echo pad_camera=Y
    echo pad_camera_2=LB
    echo pad_rear_view=B
    echo pad_rear_view_2=RB
    echo pad_pause=Start
    echo wheel_enabled=false
    echo wheel_steer_axis=0
    echo wheel_throttle_axis=1
    echo wheel_brake_axis=2
    echo wheel_invert_pedals=true
    echo wheel_combined_pedals=false
    echo wheel_deadzone=0.03
    echo wheel_linearity=1.0
    echo key_throttle=W
    echo key_throttle_2=Up
    echo key_brake=S
    echo key_brake_2=Space
    echo key_left=A
    echo key_left_2=Left
    echo key_right=D
    echo key_right_2=Right
    echo key_camera=C
    echo key_camera_2=None
    echo key_rear_view=V
    echo key_rear_view_2=None
    echo key_confirm=Return
    echo key_back=Escape
    echo key_pause=Escape
    echo key_pause_2=P
    echo.
    echo [updates]
    echo auto_check_updates=true
    echo auto_install_updates=false
    echo.
    echo [network]
    echo online_mode=false
    echo.
    echo [discord]
    echo discord_rpc=true
)

powershell -NoProfile -Command "Compress-Archive -Path '%STAGE_DIR%\*' -DestinationPath '%ZIP_PATH%' -Force"
if errorlevel 1 exit /b 1

echo [OK] Created clean portable release: %ZIP_PATH%
powershell -NoProfile -Command "Add-Type -AssemblyName System.IO.Compression.FileSystem; [System.IO.Compression.ZipFile]::OpenRead('%ZIP_PATH%').Entries | Select-Object FullName, Length | Format-Table -AutoSize"
exit /b 0
