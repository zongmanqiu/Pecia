@echo off
REM ============================================================================
REM 5_build_pecia.bat - compile Pecia itself and run the unit tests
REM ----------------------------------------------------------------------------
REM Steps (the [n/7] labels match full.bat's overall pipeline):
REM   [0/7] re-apply patches (3_patch.bat) so .thirdparty/ is up to date
REM   [4/7] build the 2 Rust FFIs (delegates to 4_build_rust.bat)
REM   [5/7] build FLTK if its lib is missing / older than any patch file (UTC ticks)
REM   [6/7] configure + build Pecia (NMake, incremental) -> build/*.exe
REM   [7/7] ctest - a real GATE: any failing test returns exit code 1
REM
REM Steps 4 is skipped when full.bat already ran it (PECIA_SKIP_RUST=1), and
REM step 0 is skipped when full.bat already ran 3_patch.bat (PECIA_SKIP_PATCH=1).
REM
REM Environment switches:
REM   PECIA_CHAINED=1      suppress the final "press any key" (set by full.bat)
REM   PECIA_SKIP_PATCH=1   do not re-run 3_patch.bat (full.bat already did)
REM   PECIA_SKIP_RUST=1    do not re-run 4_build_rust.bat (full.bat already did)
REM   PECIA_SKIP_TESTS=1   compile only, skip ctest (quick local iteration)
REM   PECIA_GUI_TESTS=1   run the full 44-test release gate (GUI + real MCP)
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
echo    Pecia  [5/7] gou jian zhu cheng xu
echo ======================================
echo.

REM ---- 0a. line endings: make the working tree match .gitattributes ----
REM core.autocrlf only touches files git checks out/commits. Files written
REM straight to disk (by an AI assistant or any editor) can carry the wrong
REM EOL, which floods file-level diffs and hides real edits. Normalize before
REM building. Non-fatal: a missing Python must never block compilation.
where python >nul 2>&1
if %ERRORLEVEL% equ 0 (
    python "%SCRIPT_DIR%normalize_eol.py" --fix --quiet >nul 2>&1
    if !ERRORLEVEL! neq 0 echo   [warn] normalize_eol.py failed - build continues
)

REM ---- 0. dependency source check (deps.txt is the single source of truth) ----
where cmake >nul 2>&1
if %ERRORLEVEL% neq 0 (
    echo   [ERROR] wei zhao dao cmake
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)

set "MISSING_DEPS="
for /f "usebackq tokens=1,* delims==" %%a in ("%DEPS_FILE%") do (
    set "dep_name=%%a"
    if not "!dep_name:~0,1!"=="#" if not "!dep_name!"=="" (
        REM Accept "name=url" and "name=url|marker"; probe the marker when given
        REM so a half-extracted tree is reported instead of failing deep inside
        REM the CMake configure step.
        set "dep_rest=%%b"
        set "dep_marker="
        for /f "tokens=1,2 delims=|" %%u in ("!dep_rest!") do set "dep_marker=%%v"

        if not exist "%THIRDPARTY%\!dep_name!" (
            echo   [ERROR] .thirdparty/!dep_name! bu cun zai
            set "MISSING_DEPS=1"
        ) else if not "!dep_marker!"=="" (
            if not exist "%THIRDPARTY%\!dep_name!\!dep_marker!" (
                echo   [ERROR] .thirdparty/!dep_name! bu wan zheng - que shao !dep_marker!
                set "MISSING_DEPS=1"
            )
        )
    )
)
if defined MISSING_DEPS (
    echo   qing xian yun xing 2_download.bat xia zai di san fang ku.
    echo   ru mu lu yi cun zai dan bao can que, shan chu gai mu lu hou chong shi.
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)

REM ---- 1. re-apply patches ---------------------------------------------------
REM full.bat already ran 3_patch.bat; it sets PECIA_SKIP_PATCH so we do not pay
REM for the copy twice. Running 5_build_pecia.bat alone still patches first.
if "%PECIA_SKIP_PATCH%"=="1" (
    echo [0/7] bu ding yi ying yong - tiao guo ^(full.bat yi zhi xing^)
) else (
    set "PECIA_CHAINED=1"
    call "%SCRIPT_DIR%3_patch.bat"
    if !ERRORLEVEL! neq 0 (
        echo   [0/7] [ERROR] 3_patch.bat shi bai
        if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
        exit /b 1
    )
    set "PECIA_CHAINED="
)
echo.

REM ---- 2. Rust FFI: delegate to 4_build_rust.bat -----------------------------
REM Step 4 owns the whole Rust side (patch sync + cargo fetch + cargo build).
REM 3_patch.bat has already run above, so tell 4_build_rust.bat not to repeat it.
if "%PECIA_SKIP_RUST%"=="1" (
    echo [4/7] Rust FFI - tiao guo ^(full.bat yi zhi xing^)
) else (
    set "PECIA_CHAINED=1"
    set "PECIA_SKIP_PATCH=1"
    call "%SCRIPT_DIR%4_build_rust.bat"
    if !ERRORLEVEL! neq 0 (
        echo   [4/7] [ERROR] 4_build_rust.bat shi bai
        if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
        exit /b 1
    )
    set "PECIA_CHAINED="
)
echo.

REM ---- 3. FLTK: rebuild if missing or patches are newer (UTC ticks) ----------
echo [5/7] jian cha FLTK...
set "FLTK_SRC=%THIRDPARTY%\fltk-1.4.5"
set "FLTK_BUILD=%FLTK_SRC%\build"
set "FLTK_LIB=%FLTK_BUILD%\lib\fltk.lib"
if not exist "%FLTK_LIB%" set "FLTK_LIB=%FLTK_BUILD%\lib\Release\fltk.lib"
set "FLTK_PATCH_SRC=%PATCHES%\fltk-1.4.5"

if not exist "%FLTK_SRC%" (
    echo   [ERROR] .thirdparty/fltk-1.4.5 bu cun zai - qing xian yun xing 2_download.bat
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)

if not exist "%FLTK_LIB%" (
    set "FLTK_NEED=1"
) else (
    REM Numeric UTC ticks comparison: FOR timestamp strings are locale-dependent (V-49),
    REM so string gtr silently misses rebuilds under e.g. en-US M/d/yyyy.
    REM Fail closed: if PowerShell fails to answer, treat the lib as stale.
    set "FLTK_NEED=1"
    for /f "usebackq delims=" %%T in (`powershell -NoProfile -ExecutionPolicy Bypass -Command "$lib=(Get-Item -LiteralPath $env:FLTK_LIB).LastWriteTimeUtc.Ticks; $newest=[long]0; foreach ($p in (Get-ChildItem -LiteralPath $env:FLTK_PATCH_SRC -Recurse -File)) { $t=$p.LastWriteTimeUtc.Ticks; if ($t -gt $newest) { $newest=$t } }; if ($newest -gt $lib) { '1' } else { '0' }"`) do (
        if "%%T"=="0" set "FLTK_NEED=0"
    )
    REM 2026-10-23: check the OUTPUT, not only timestamps.
    REM   Fl_Menu.cxx calls peciaMenuShadowShown/Hidden and supplies an empty
    REM   fallback through /alternatename, so a library built from UNPATCHED
    REM   sources still links and still runs - it just silently loses the menu
    REM   shadow. That is not hypothetical: an old patch set overwrote the
    REM   sources, FLTK was rebuilt from them, the sources were restored, and
    REM   this timestamp check called the library up to date forever after.
    REM   A copy also refreshes mtime, so "patches newer than lib" proves
    REM   nothing. Ask the archive itself: every pecia* hook the patch
    REM   declares must be inside it.
    powershell -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT_DIR%check_fltk_patch.ps1" -Lib "!FLTK_LIB!" -PatchDir "%PATCHES%\fltk-1.4.5"
    if !ERRORLEVEL! neq 0 (
        echo   [WARN] FLTK ku que shao bu ding fu hao - qiang zhi zhong bian
        set "FLTK_NEED=1"
        set "FLTK_FORCE=1"
    )
)

if "!FLTK_NEED!"=="1" (
    echo   FLTK xu yao bian yi...
    if "!FLTK_FORCE!"=="1" (
        REM A forced rebuild must not become a no-op. When the library was built
        REM from sources that have since been restored, the .obj files can look
        REM NEWER than the sources, so nmake would compile nothing and relink
        REM the same broken archive. Drop the archive and the object files.
        REM
        REM Delete only *.obj, never the .dir directory: it also holds CMake's
        REM generated flags.make/build.make, and removing those leaves nmake
        REM with no rules at all ("FLTK build failed" with nothing to compile).
        REM If that directory is already gone, the only safe move is a clean
        REM reconfigure, which the REUSE check below then performs.
        if exist "!FLTK_LIB!" del /q "!FLTK_LIB!"
        if exist "%FLTK_BUILD%\src\CMakeFiles\fltk.dir\build.make" (
            del /s /q "%FLTK_BUILD%\src\CMakeFiles\fltk.dir\*.obj" 2>nul
        ) else (
            if exist "%FLTK_BUILD%" rd /s /q "%FLTK_BUILD%"
        )
    )
    REM NMake Makefiles is single-config; mixing generators in one dir is not
    REM allowed, so wipe a stale non-NMake build dir before configuring.
    set "REUSE="
    if exist "%FLTK_BUILD%\CMakeCache.txt" (
        findstr /C:"CMAKE_GENERATOR:INTERNAL=NMake Makefiles" "%FLTK_BUILD%\CMakeCache.txt" >nul 2>&1
        if !ERRORLEVEL! equ 0 (
            REM CMakeCache.txt alone is not enough: a half-cleaned build dir keeps
            REM the cache but loses the generated build.make, and nmake then dies
            REM with U1052 while the script reports a generic build failure. Only
            REM reuse the directory when the generated rules are still intact.
            if exist "%FLTK_BUILD%\src\CMakeFiles\fltk.dir\build.make" set "REUSE=1"
        )
    )
    if not defined REUSE (
        if exist "%FLTK_BUILD%" rmdir /s /q "%FLTK_BUILD%"
        mkdir "%FLTK_BUILD%"
        cd /d "%FLTK_BUILD%"
        echo   pei zhi CMake -G NMake Makefiles ...
        cmake "%FLTK_SRC%" -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release -DFLTK_BUILD_EXAMPLES=OFF -DFLTK_BUILD_TEST=OFF -DFLTK_BUILD_FLUID=OFF -DFLTK_BUILD_FLTK_OPTIONS=OFF -DOPTION_USE_SYSTEM_ZLIB=OFF -DOPTION_USE_SYSTEM_LIBJPEG=OFF -DOPTION_USE_SYSTEM_LIBPNG=OFF
        if !ERRORLEVEL! neq 0 (
            echo   [ERROR] FLTK CMake pei zhi shi bai
            if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
            exit /b 1
        )
    ) else (
        cd /d "%FLTK_BUILD%"
    )
    cmake --build .
    if !ERRORLEVEL! neq 0 (
        echo   [ERROR] FLTK bian yi shi bai
        if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
        exit /b 1
    )
    REM Re-check AFTER the rebuild. If the sources in .thirdparty are not the
    REM archived ones (e.g. an old patch set left them behind), the fresh
    REM library is still wrong - and shipping it would silently drop a feature
    REM again. A wrong library must never pass this step, so fail the build
    REM instead of continuing with a warning.
    REM
    REM Re-probe the archive path first: when the library was missing before the
    REM rebuild, FLTK_LIB above was repointed at lib\Release\ (which this FLTK
    REM never produces), so checking it now would report a missing file instead
    REM of a missing hook.
    set "FLTK_LIB=%FLTK_BUILD%\lib\fltk.lib"
    if not exist "!FLTK_LIB!" set "FLTK_LIB=%FLTK_BUILD%\lib\Release\fltk.lib"
    powershell -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT_DIR%check_fltk_patch.ps1" -Lib "!FLTK_LIB!" -PatchDir "%PATCHES%\fltk-1.4.5"
    if !ERRORLEVEL! neq 0 (
        echo   [ERROR] FLTK ku reng que shao bu ding fu hao
        echo           .thirdparty/fltk-1.4.5 yu patches/fltk-1.4.5 bu yi zhi?
        echo           xian yun xing 3_patch.bat, ran hou chong shi
        if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
        exit /b 1
    )
) else (
    echo   FLTK wu xu zhong bian
)
echo.

REM ---- 4. Pecia --------------------------------------------------------------
echo [6/7] CMake gou jian Pecia...
set "NEED_CONFIGURE=1"
if exist "%BUILD_DIR%\CMakeCache.txt" (
    findstr /C:"CMAKE_GENERATOR:INTERNAL=NMake Makefiles" "%BUILD_DIR%\CMakeCache.txt" >nul 2>&1
    if !ERRORLEVEL! equ 0 set "NEED_CONFIGURE=0"
    if "!NEED_CONFIGURE!"=="0" (
        echo   fu yong yi you NMake gou jian mu lu
    ) else (
        echo   gou jian qi bu yi zhi, qing li chong xin pei zhi
        rmdir /s /q "%BUILD_DIR%"
    )
)
mkdir "%BUILD_DIR%" 2>nul
cd /d "%BUILD_DIR%"

if "!NEED_CONFIGURE!"=="1" (
    echo   yun xing cmake pei zhi -G NMake Makefiles ...
    cmake "%PROJECT_ROOT%\main" -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release
    if !ERRORLEVEL! neq 0 (
        echo   [ERROR] CMake pei zhi shi bai
        if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
        exit /b 1
    )
) else (
    cmake "%PROJECT_ROOT%\main"
    if !ERRORLEVEL! neq 0 (
        echo   [ERROR] CMake pei zhi shi bai
        if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
        exit /b 1
    )
)

REM --- header dependencies -----------------------------------------------------
REM CMakeLists sets CMAKE_DEPENDS_USE_COMPILER=FALSE for Makefile generators,
REM so CMake's own include scanner tracks headers and rebuilds only the TUs
REM that include a changed .h. Do NOT reintroduce the old "delete every object"
REM guard here: it turned every header edit into a full rebuild.

echo   bian yi Release...
set "BUILD_LOG=%PROJECT_ROOT%\temp\pecia_build.log"
if not exist "%PROJECT_ROOT%\temp" mkdir "%PROJECT_ROOT%\temp" 2>nul
cmake --build . > "%BUILD_LOG%" 2>&1
set "BUILD_RC=!ERRORLEVEL!"
type "%BUILD_LOG%"
if !BUILD_RC! neq 0 (
    echo   [ERROR] bian yi shi bai
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)
REM [6/7] link gate (V-51): /FORCE:MULTIPLE is limited to the two Rust
REM staticlibs. Fail if any LNK4006 involves a first-party .obj or another lib.
powershell -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT_DIR%check_link_duplicates.ps1" -Log "!BUILD_LOG!"
if !ERRORLEVEL! neq 0 (
    echo   [ERROR] LNK4006 check failed - unexpected duplicate symbol definitions
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)
echo   gou jian wan cheng
echo.

REM ---- 5. tests --------------------------------------------------------------
REM ctest is a GATE, not a report. The default gate excludes tests labelled gui so
REM normal builds create no visible windows. Set PECIA_GUI_TESTS=1 for the full
REM 44-test release gate, or PECIA_SKIP_TESTS=1 for compile-only iteration.
if "%PECIA_SKIP_TESTS%"=="1" (
    echo [7/7] ce shi - tiao guo - PECIA_SKIP_TESTS=1
    echo.
    echo ======================================
    echo    gou jian wan cheng - ce shi wei yun xing
    echo ======================================
    echo.
    cd /d "%SCRIPT_DIR%"
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 0
)

if "%PECIA_GUI_TESTS%"=="1" (
    echo [7/7] yun xing wan zheng ce shi - bao kuo GUI he zhen shi MCP...
    set "PECIA_MCP_GATE=1"
    ctest --output-on-failure
) else (
    echo [7/7] yun xing wu chuang kou ce shi - gui ce shi tiao guo...
    ctest -LE gui --output-on-failure
)
if !ERRORLEVEL! neq 0 (
    echo.
    echo   [ERROR] ce shi shi bai - gou jian bu tong guo
    echo           xiang qing jian shang fang ctest shu chu
    echo           jin xiang bian yi bu pao ce shi: she PECIA_SKIP_TESTS=1
    echo.
    cd /d "%SCRIPT_DIR%"
    if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
    exit /b 1
)
echo   suo you ce shi tong guo

echo.
echo ======================================
echo    gou jian wan cheng
echo ======================================
echo.
echo shu chu mu lu: %OUTPUT_DIR%
echo   Pecia.exe
echo   lang/  theme/  script/
echo.

cd /d "%SCRIPT_DIR%"
if not "!PECIA_CHAINED!"=="1" if not "!PECIA_NO_PAUSE!"=="1" pause
exit /b 0
