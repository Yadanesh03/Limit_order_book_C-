@echo off
rem Build with MSVC without needing CMake.
rem   build.bat            build everything (server, tests, bench)
rem   build.bat test       build + run the test suite
rem   build.bat server     build only the server
rem   build.bat bench      build + run the engine benchmark (vs simpler designs)
rem   build.bat codec      build + run the binary vs JSON benchmark
rem   build.bat rtt        build + run the round-trip latency benchmark (needs Node)
setlocal
cd /d "%~dp0"

where cl >nul 2>nul
if not errorlevel 1 goto :have_cl
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :no_vs
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR goto :no_vs
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
where cl >nul 2>nul
if errorlevel 1 goto :no_vs
goto :have_cl

:no_vs
echo [build] Could not find Visual Studio with C++ tools. Install "Desktop development with C++",
echo         or run this from a "x64 Native Tools Command Prompt".
exit /b 1

:have_cl
if not exist build mkdir build
set "CXXFLAGS=/nologo /std:c++20 /EHsc /O2 /Oi /GL /W4 /permissive- /utf-8 /DNDEBUG /Iinclude /Iserver /Fobuild\ /Fdbuild\"
set "LDFLAGS=/link /LTCG /nologo"
set "TARGET=%~1"
if "%TARGET%"=="" set "TARGET=all"

if /i "%TARGET%"=="all"    goto :all
if /i "%TARGET%"=="test"   goto :test
if /i "%TARGET%"=="tests"  goto :test
if /i "%TARGET%"=="server" goto :server
if /i "%TARGET%"=="bench"  goto :bench
if /i "%TARGET%"=="codec"  goto :codec
if /i "%TARGET%"=="rtt"    goto :rtt
echo [build] unknown target "%TARGET%"
exit /b 1

:all
call :build_server || exit /b 1
call :build_tests  || exit /b 1
call :build_bench  || exit /b 1
call :build_codec  || exit /b 1
call :build_rtt    || exit /b 1
echo [build] done: lob_server, lob_tests, lob_bench, lob_codec_bench, lob_rtt_bench in build\
exit /b 0

:test
call :build_tests || exit /b 1
build\lob_tests.exe
exit /b %errorlevel%

:server
call :build_server
exit /b %errorlevel%

:bench
call :build_bench || exit /b 1
build\lob_bench.exe
exit /b %errorlevel%

:codec
call :build_codec || exit /b 1
build\lob_codec_bench.exe || exit /b 1
where node >nul 2>nul
if errorlevel 1 goto :no_node
node bench\codec_bench.mjs
exit /b %errorlevel%
:no_node
echo [build] Node not found: skipped the browser-side half of the JSON benchmark
exit /b 0

:rtt
call :build_server || exit /b 1
call :build_rtt || exit /b 1
node bench\rtt.mjs
exit /b %errorlevel%

:build_server
echo [build] lob_server
cl %CXXFLAGS% server\main.cpp /Febuild\lob_server.exe %LDFLAGS% ws2_32.lib
exit /b %errorlevel%

:build_tests
echo [build] lob_tests
cl %CXXFLAGS% /Itests tests\test_main.cpp tests\test_protocol.cpp /Febuild\lob_tests.exe %LDFLAGS%
exit /b %errorlevel%

:build_bench
echo [build] lob_bench
cl %CXXFLAGS% /Itests bench\bench_main.cpp /Febuild\lob_bench.exe %LDFLAGS%
exit /b %errorlevel%

:build_codec
echo [build] lob_codec_bench
cl %CXXFLAGS% /Itests bench\codec_bench.cpp /Febuild\lob_codec_bench.exe %LDFLAGS%
exit /b %errorlevel%

:build_rtt
echo [build] lob_rtt_bench
cl %CXXFLAGS% bench\rtt_bench.cpp /Febuild\lob_rtt_bench.exe %LDFLAGS% ws2_32.lib
exit /b %errorlevel%
