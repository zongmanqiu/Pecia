@echo off
REM ============================================================================
REM full.bat - the one script to run (double-click this on a fresh clone)
REM ----------------------------------------------------------------------------
REM Runs the complete build pipeline in order:
REM
REM   [1/7] 1_check_env.bat      verify the toolchain is installed
REM   [2/7] 2_download.bat       download + extract the C/C++ third-party libs
REM   [3/7] 3_patch.bat          apply main/tools/patches/ into .thirdparty/
REM   [4/7] 4_build_rust.bat     cargo fetch + build the 2 Rust FFI static libs
REM   [5/7] 5_build_pecia.bat    build FLTK
REM   [6/7] 5_build_pecia.bat    configure + build Pecia -> build/*.exe
REM   [7/7] 5_build_pecia.bat    run all unit tests incl. GUI - acts as a GATE
REM
REM Steps 5-7 all live in 5_build_pecia.bat because they share one CMake tree.
REM Step 7 is a gate, not a report: a failing test makes 5_build_pecia.bat
REM return 1, which stops this pipeline before it prints "all done".
REM
REM Each step is also runnable on its own - handy when only one thing changed:
REM   * new machine / no toolchain      -> 1_check_env.bat
REM   * added or broken a library       -> 2_download.bat
REM   * changed main/tools/patches/           -> 3_patch.bat  (+ 4 or 5 to rebuild)
REM   * changed Rust FFI code           -> 4_build_rust.bat (+ 5_build_pecia.bat)
REM   * changed C++ code only           -> 5_build_pecia.bat
REM
REM Flags this script sets for its children:
REM   PECIA_CHAINED=1      suppress intermediate "press any key" prompts
REM   PECIA_SKIP_PATCH=1   5_build_pecia.bat must not re-run 3_patch.bat
REM   PECIA_SKIP_RUST=1    5_build_pecia.bat must not re-run 4_build_rust.bat
REM   PECIA_GUI_TESTS=1    release pipeline runs the full 44-test gate
REM   PECIA_MCP_GATE=1     the mcp_stdio gate performs a real Pecia handshake
REM
REM The flags are set inside this script's own setlocal scope. Child scripts
REM inherit them, while the caller's environment is restored at endlocal.
REM Delayed expansion is also required for the error checks below: inside a
REM "for" block, "%ERRORLEVEL%" is expanded once at parse time and would keep
REM the value from before the call.
setlocal enabledelayedexpansion

set "PECIA_CHAINED=1"
set "PECIA_GUI_TESTS=1"
set "PECIA_MCP_GATE=1"
set "PECIA_SKIP_PATCH=1"
set "PECIA_SKIP_RUST=1"

echo ##################################################
echo #  Pecia - wan zheng gou jian liu cheng
echo ##################################################
echo.
echo shu chu jiang wei yu: %~dp0..\..\..\build\
echo.

call "%~dp0_common.bat"
if !ERRORLEVEL! neq 0 (
    echo.
    echo [ERROR] _common.bat shi bai - liu cheng zhong zhi
    set "PECIA_FAILED=1"
    goto :done
)

set "PIPELINE=1_check_env 2_download 3_patch 4_build_rust 5_build_pecia"

for %%S in (%PIPELINE%) do (
    if not defined PECIA_FAILED (
        echo.
        echo --------------------------------------------------
        echo   ^>^> %%S.bat
        echo --------------------------------------------------
        call "%~dp0%%S.bat"
        if !ERRORLEVEL! neq 0 (
            echo.
            echo [ERROR] %%S.bat shi bai - liu cheng zhong zhi
            set "PECIA_FAILED=1"
        )
    )
)

:done
set "EXIT_CODE=0"
if defined PECIA_FAILED set "EXIT_CODE=1"

echo.
if "%EXIT_CODE%"=="1" (
    echo ======================================
    echo    liu cheng zhong zhi - you bu zhou shi bai
    echo ======================================
) else (
    echo ======================================
    echo    quan bu liu cheng wan cheng
    echo ======================================
    echo.
    echo shu chu mu lu: %~dp0..\..\..\build\
    echo   Pecia.exe
    echo   lang/  theme/  script/
)
echo.
if not "!PECIA_NO_PAUSE!"=="1" pause
REM Freeze the code before endlocal wipes the flags used to compute it, then
REM leave the original (pre-setlocal) environment behind.
endlocal & exit /b %EXIT_CODE%
