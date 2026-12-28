@echo off
REM ============================================================================
REM 4_build_rust.bat - fetch Rust dependencies and build the two FFI static libs
REM ----------------------------------------------------------------------------
REM Pecia's Markdown preview renders Mermaid diagrams and LaTeX formulas through
REM two Rust FFI crates that we wrote ourselves:
REM
REM   .thirdparty/mermaid-rs-renderer-0.3.1/mmdr-ffi/  -> mermaid_ffi.lib
REM   .thirdparty/RaTeX-0.1.16/ratex-ffi/              -> ratex_ffi.lib
REM
REM Both need a Rust toolchain AND their upstream crates downloaded from
REM crates.io. This script does the two things that the C/C++ libraries do not
REM need:
REM
REM   * cargo fetch          - download the crates.io dependency graph up front
REM   * cargo build --release --locked - compile everything into a static .lib
REM
REM Patches are synced from main/tools/patches/ before building (unless
REM PECIA_SKIP_PATCH=1). Cargo's native fingerprint decides whether a crate is
REM Fresh or must be recompiled. Never judge freshness from tools/patches mtime
REM against .thirdparty/: cargo would see the old unpatched .thirdparty/ sources
REM as Fresh, do nothing, and this script would print OK for a stale lib (V-48).
REM
REM Environment switches:
REM   PECIA_CHAINED=1         suppress the final "press any key" (set by full.bat)
REM   PECIA_SKIP_PATCH=1      caller already ran 3_patch.bat
REM   PECIA_FORCE_REBUILD=1   delete the .lib first so Cargo must rebuild it
REM
REM Run from main\build\. Plain cmd is fine.
REM ============================================================================

setlocal enabledelayedexpansion

call "%~dp0_common.bat"
if %ERRORLEVEL% neq 0 (
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)

echo ======================================
echo    Pecia  [4/7] bian yi Rust FFI ku
echo ======================================
echo.

REM ---- sync patches first: .thirdparty/ must match tools/patches/ -------------
if not "%PECIA_SKIP_PATCH%"=="1" (
    set "PECIA_CHAINED_OLD=%PECIA_CHAINED%"
    set "PECIA_CHAINED=1"
    call "%SCRIPT_DIR%3_patch.bat"
    if !ERRORLEVEL! neq 0 (
        set "PECIA_CHAINED=%PECIA_CHAINED_OLD%"
        echo   [ERROR] 3_patch.bat shi bai
        if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
        exit /b 1
    )
    set "PECIA_CHAINED=%PECIA_CHAINED_OLD%"
)

where cargo >nul 2>&1
if %ERRORLEVEL% neq 0 (
    echo   [ERROR] wei zhao dao cargo - qing an zhuang Rust: https://rustup.rs
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)

REM ---- both FFI shells must have been placed by 3_patch.bat ------------------
set "FFI_FAIL=0"
if not exist "%MMDR_FFI_DIR%\Cargo.toml" (
    echo   [ERROR] que shao %MMDR_FFI_DIR%\Cargo.toml
    set "FFI_FAIL=1"
)
if not exist "%RATEX_FFI_DIR%\Cargo.toml" (
    echo   [ERROR] que shao %RATEX_FFI_DIR%\Cargo.toml
    set "FFI_FAIL=1"
)
if "!FFI_FAIL!"=="1" (
    echo   qing xian yun xing 3_patch.bat
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)

REM ===========================================================================
REM 1. cargo fetch - pre-download the crates.io dependency graph
REM ===========================================================================
echo [1/3] yu xia zai Rust yi lai...
echo.
echo   mermaid-ffi:
call "%SCRIPT_DIR%_common.bat" :fetch_rust_deps "%MMDR_FFI_DIR%"
if !ERRORLEVEL! neq 0 (
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)
echo.
echo   ratex-ffi:
call "%SCRIPT_DIR%_common.bat" :fetch_rust_deps "%RATEX_FFI_DIR%"
if !ERRORLEVEL! neq 0 (
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)
echo.

REM ===========================================================================
REM 2+3. build the two static libraries (Cargo fingerprint + --locked)
REM ===========================================================================
set "FORCE="
if /I "%PECIA_FORCE_REBUILD%"=="1" set "FORCE=1"

set "BUILT=0"

call :build_one "%MMDR_FFI_DIR%" "mermaid_ffi.lib" "mmdr-ffi" 2
if !ERRORLEVEL! neq 0 (
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)

call :build_one "%RATEX_FFI_DIR%" "ratex_ffi.lib" "ratex-ffi" 3
if !ERRORLEVEL! neq 0 (
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)

echo.
echo ======================================
echo    Rust FFI ku zhun bei wan cheng
echo ======================================
echo.
echo   yi jian cha: %BUILT% ge FFI ku ^(Cargo zhi wen zi dong pan ding zeng liang^)
echo.
echo shu chu:
echo   %MMDR_FFI_DIR%\target\release\mermaid_ffi.lib
echo   %RATEX_FFI_DIR%\target\release\ratex_ffi.lib
echo.

cd /d "%SCRIPT_DIR%"
if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
exit /b 0


REM ============================================================================
REM :build_one <ffi-dir> <lib-name> <label> <step-no>
REM   Calls cargo build --release --locked on the synced .thirdparty/ source;
REM   Cargo's own fingerprint decides Fresh vs recompile. Returns 1 on failure.
REM ============================================================================
:build_one
set "B_FFI_DIR=%~1"
set "B_LIB_NAME=%~2"
set "B_LABEL=%~3"
set "B_STEP=%~4"

set "B_LIB=%B_FFI_DIR%\target\release\%B_LIB_NAME%"

echo [!B_STEP!/3] jian cha %B_LABEL%...
if defined FORCE if exist "%B_LIB%" del /q "%B_LIB%"

pushd "%B_FFI_DIR%"
cargo build --release --locked
if !ERRORLEVEL! neq 0 (
    popd
    echo   [ERROR] %B_LABEL% bian yi shi bai
    exit /b 1
)
popd

if not exist "%B_LIB%" (
    echo   [ERROR] bian yi jie shu dan wei zhao dao %B_LIB_NAME%
    exit /b 1
)
echo   OK - %B_LIB_NAME%
set /a BUILT+=1
exit /b 0
