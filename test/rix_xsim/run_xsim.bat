@echo off
setlocal EnableExtensions
if "%~4"=="" (
  echo Usage: run_xsim.bat ROOT OUT SCENE LATENCY [if^|ef]
  exit /b 2
)
set ROOT=%~1
set OUT=%~2
set SCENE=%~3
set LATENCY=%~4
set VARIANT=%~5
set XVLOG_VARIANT=
if "%VARIANT%"=="" set VARIANT=ef
if /I "%VARIANT%"=="ef" (
  set XVLOG_VARIANT=-d RASTERIX_VARIANT_EF
) else (
  echo RasterIX EF is the only supported variant
  exit /b 2
)
if "%RASTERIX_TMU_COUNT%"=="" set RASTERIX_TMU_COUNT=1
if not "%RASTERIX_TMU_COUNT%"=="1" if not "%RASTERIX_TMU_COUNT%"=="2" (
  echo RASTERIX_TMU_COUNT must be 1 or 2
  exit /b 2
)
set XVLOG_TMU=
if "%RASTERIX_TMU_COUNT%"=="2" set XVLOG_TMU=-d RASTERIX_TMU_COUNT_2
set XVLOG_STENCIL=
if defined RASTERIX_STENCIL set XVLOG_STENCIL=-d RIX_XSIM_ENABLE_STENCIL
if "%POLL_LIMIT%"=="" set POLL_LIMIT=2000000
if "%TRACE_PIPE%"=="" set TRACE_PIPE=0
set OUT_FWD=%OUT:\=/%
set SHARED_ARG=
if defined SHARED set SHARED_ARG=--testplusarg "SHARED=1"
set DMA_ARG=
if defined DMA_BURST set DMA_ARG=--testplusarg "DMA_BURST=1"
set COLOR_SWAP_ARG=
if defined COLOR_BYTE_SWAP set COLOR_SWAP_ARG=--testplusarg "COLOR_BYTE_SWAP=1"
set DISABLE_ARG=
if defined DISABLE_DURING_WORK set DISABLE_ARG=--testplusarg "DISABLE_DURING_WORK=1"
set TRACE_ARGS=
if defined TRACE_AXI set TRACE_ARGS=--testplusarg "TRACE_AXI=%TRACE_AXI%"
if defined DEADLOCK_LIMIT set TRACE_ARGS=%TRACE_ARGS% --testplusarg "DEADLOCK_LIMIT=%DEADLOCK_LIMIT%"
if defined RAND_SEED set TRACE_ARGS=%TRACE_ARGS% --testplusarg "RAND_SEED=%RAND_SEED%"
if defined RAND_LATENCY set TRACE_ARGS=%TRACE_ARGS% --testplusarg "RAND_LATENCY=%RAND_LATENCY%"
set SYNTH_CMD=%OUT_FWD%/%SCENE%.hex
set MEMFETCH_ARG=
if /I "%MEMFETCH%"=="1" set SYNTH_CMD=%OUT_FWD%/%SCENE%_memfetch.hex
if /I "%MEMFETCH%"=="1" set MEMFETCH_ARG=--testplusarg "CMD_DDR=%OUT_FWD%/%SCENE%_memfetch.ddr"
if /I "%MEMFETCH%"=="split" set SYNTH_CMD=%OUT_FWD%/%SCENE%_memfetch-split.hex
if /I "%MEMFETCH%"=="split" set MEMFETCH_ARG=--testplusarg "CMD_DDR=%OUT_FWD%/%SCENE%_memfetch-split.ddr"
set CAPTURE_CMDS=
set CAPTURE_DDR=
if exist "%OUT%\%SCENE%\commands.hex" (
  set CAPTURE_CMDS=%OUT_FWD%/%SCENE%/commands.hex
) else if exist "%OUT%\%SCENE%\command.hex" (
  set CAPTURE_CMDS=%OUT_FWD%/%SCENE%/command.hex
)
if defined CAPTURE_CMDS (
  if not exist "%OUT%\%SCENE%\ddr.hex" (
    echo Capture scene requires "%OUT%\%SCENE%\ddr.hex"
    exit /b 2
  )
  set CAPTURE_DDR=%OUT_FWD%/%SCENE%/ddr.hex
  if exist "%OUT%\%SCENE%\handoff.ddr" set CAPTURE_PATCH=%OUT_FWD%/%SCENE%/handoff.ddr
)
if not exist "%OUT%" mkdir "%OUT%"
call D:\Xilinx\Vivado\2018.3\settings64.bat
if errorlevel 1 exit /b %errorlevel%
cd /d "%OUT%"
if exist xsim.dir rmdir /s /q xsim.dir
set SIMROOT=%OUT%\sim_rtl
call py -3 "%ROOT%\test\rix_xsim\prepare_xsim_sources.py" "%ROOT%" "%SIMROOT%"
if errorlevel 1 exit /b %errorlevel%
for %%F in ("%SIMROOT%\3rdParty\*.v") do call xvlog --relax -sv -d UNITTEST -i "%SIMROOT%\RasterIX" -i "%SIMROOT%\Float\rtl\float" -i "%SIMROOT%\3rdParty" -i "%SIMROOT%\3rdParty\verilog-axi" -i "%SIMROOT%\3rdParty\verilog-axis" "%%F"
if errorlevel 1 exit /b %errorlevel%
for %%F in ("%SIMROOT%\3rdParty\verilog-axi\*.v") do call xvlog --relax -sv -d UNITTEST -i "%SIMROOT%\RasterIX" -i "%SIMROOT%\Float\rtl\float" -i "%SIMROOT%\3rdParty" -i "%SIMROOT%\3rdParty\verilog-axi" -i "%SIMROOT%\3rdParty\verilog-axis" "%%F"
if errorlevel 1 exit /b %errorlevel%
for %%F in ("%SIMROOT%\3rdParty\verilog-axis\*.v") do call xvlog --relax -sv -d UNITTEST -i "%SIMROOT%\RasterIX" -i "%SIMROOT%\Float\rtl\float" -i "%SIMROOT%\3rdParty" -i "%SIMROOT%\3rdParty\verilog-axi" -i "%SIMROOT%\3rdParty\verilog-axis" "%%F"
if errorlevel 1 exit /b %errorlevel%
for %%F in ("%SIMROOT%\Float\rtl\float\*.v") do call xvlog --relax -sv -d UNITTEST -i "%SIMROOT%\RasterIX" -i "%SIMROOT%\Float\rtl\float" -i "%SIMROOT%\3rdParty" -i "%SIMROOT%\3rdParty\verilog-axi" -i "%SIMROOT%\3rdParty\verilog-axis" "%%F"
if errorlevel 1 exit /b %errorlevel%
for %%F in ("%SIMROOT%\RasterIX\*.v") do call xvlog --relax -sv -d UNITTEST -i "%SIMROOT%\RasterIX" -i "%SIMROOT%\Float\rtl\float" -i "%SIMROOT%\3rdParty" -i "%SIMROOT%\3rdParty\verilog-axi" -i "%SIMROOT%\3rdParty\verilog-axis" "%%F"
if errorlevel 1 exit /b %errorlevel%
call xvlog --relax -sv -d UNITTEST %XVLOG_VARIANT% %XVLOG_TMU% %XVLOG_STENCIL% -i "%SIMROOT%\RasterIX" -i "%SIMROOT%\Float\rtl\float" -i "%SIMROOT%\3rdParty" -i "%SIMROOT%\3rdParty\verilog-axi" -i "%SIMROOT%\3rdParty\verilog-axis" "%ROOT%\rtl\zz9k_rix\zz9k_rasterix.v" "%ROOT%\test\rix_xsim\tb_zz9k_rasterix.sv"
if errorlevel 1 exit /b %errorlevel%
call xvlog --relax "%XILINX_VIVADO%\data\verilog\src\glbl.v"
if errorlevel 1 exit /b %errorlevel%
call xelab -debug typical -timescale 1ns/1ps -L xpm -L unisims_ver -top tb_zz9k_rasterix -top glbl -snapshot tb_zz9k_rasterix_sim
if errorlevel 1 exit /b %errorlevel%
if defined CAPTURE_CMDS (
  if defined CAPTURE_PATCH (
    call xsim tb_zz9k_rasterix_sim -runall --testplusarg "CMDS=%CAPTURE_CMDS%" --testplusarg "DDR=%CAPTURE_DDR%" --testplusarg "PATCH=%CAPTURE_PATCH%" --testplusarg "PATCH_AFTER=0" --testplusarg "PPM=%OUT_FWD%/%SCENE%/frame.ppm" --testplusarg "SCENE=%SCENE%" --testplusarg "LATENCY=%LATENCY%" --testplusarg "POLL_LIMIT=%POLL_LIMIT%" --testplusarg "TRACE_PIPE=%TRACE_PIPE%" %SHARED_ARG% %DMA_ARG% %COLOR_SWAP_ARG% %DISABLE_ARG% %TRACE_ARGS%
  ) else (
    call xsim tb_zz9k_rasterix_sim -runall --testplusarg "CMDS=%CAPTURE_CMDS%" --testplusarg "DDR=%CAPTURE_DDR%" --testplusarg "PPM=%OUT_FWD%/%SCENE%/frame.ppm" --testplusarg "SCENE=%SCENE%" --testplusarg "LATENCY=%LATENCY%" --testplusarg "POLL_LIMIT=%POLL_LIMIT%" --testplusarg "TRACE_PIPE=%TRACE_PIPE%" %SHARED_ARG% %DMA_ARG% %COLOR_SWAP_ARG% %DISABLE_ARG% %TRACE_ARGS%
  )
) else (
  call xsim tb_zz9k_rasterix_sim -runall --testplusarg "CMD=%SYNTH_CMD%" %MEMFETCH_ARG% --testplusarg "TEXTURE=%OUT_FWD%/textures.hex" --testplusarg "PPM=%OUT_FWD%/%SCENE%.ppm" --testplusarg "SCENE=%SCENE%" --testplusarg "LATENCY=%LATENCY%" --testplusarg "POLL_LIMIT=%POLL_LIMIT%" --testplusarg "TRACE_PIPE=%TRACE_PIPE%" %SHARED_ARG% %DMA_ARG% %COLOR_SWAP_ARG% %DISABLE_ARG% %TRACE_ARGS%
)
exit /b %errorlevel%
