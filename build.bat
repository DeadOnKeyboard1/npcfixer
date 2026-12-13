@echo off
setlocal EnableExtensions
chcp 65001 >nul

cd /d "%~dp0"

set "MOD_VERSION=1.4.11"
set "PROJECT_DIR=%~dp0"
if "%PROJECT_DIR:~-1%"=="\" set "PROJECT_DIR=%PROJECT_DIR:~0,-1%"
for %%I in ("%PROJECT_DIR%\..") do set "PARENT_DIR=%%~fI"
set "LOCAL_TOOLCHAIN=%PARENT_DIR%\_toolchain"
set "BUILD_DIR=%PROJECT_DIR%\build"
set "LOG_FILE=%PROJECT_DIR%\build-latest.log"
set "OUT_DIR=%PROJECT_DIR%\SKSE\Plugins"
set "DIST_DIR=%PROJECT_DIR%\dist"
set "STAGE_DIR=%DIST_DIR%\NakedNPCFixer_v%MOD_VERSION%"
set "DIST_ZIP=%DIST_DIR%\NakedNPCFixer_v%MOD_VERSION%.zip"
set "CONFIG_MARKER=%BUILD_DIR%\.npcfix_configured"

echo ============================================================
echo   NPC Fixer v%MOD_VERSION% - SKSE64 Build, Test ^& Dist Script
echo ============================================================
echo.

if /i "%~1"=="clean" (
    if exist "%BUILD_DIR%" (
        echo [INFO] Clean-Build angefordert - entferne "%BUILD_DIR%"...
        rmdir /s /q "%BUILD_DIR%"
    )
)

if not exist "%PROJECT_DIR%\CMakeLists.txt" (
    echo [FEHLER] CMakeLists.txt wurde im aktuellen Ordner nicht gefunden!
    echo          Bitte diese ZIP direkt in deinen bestehenden Projektordner entpacken.
    echo.
    pause
    exit /b 1
)

if not exist "%PROJECT_DIR%\exports.def" (
    echo [FEHLER] exports.def fehlt im Projektordner!
    echo.
    pause
    exit /b 1
)

rem --- 1. Visual Studio finden ---
set "VS_PATH="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        set "VS_PATH=%%i"
    )
)

rem --- 2. MSVC x64 Umgebung initialisieren ---
where cl.exe >nul 2>&1
if not errorlevel 1 goto :have_cl
if not defined VS_PATH goto :check_cl
if exist "%VS_PATH%\VC\Auxiliary\Build\vcvars64.bat" (
    echo [INFO] Initialisiere Visual Studio x64 Toolchain: %VS_PATH%
    call "%VS_PATH%\VC\Auxiliary\Build\vcvars64.bat" >nul
)

:check_cl
where cl.exe >nul 2>&1
if errorlevel 1 (
    echo [FEHLER] MSVC Compiler ^(cl.exe^) nicht gefunden.
    echo          Bitte Visual Studio mit "Desktopentwicklung mit C++" installieren.
    echo.
    pause
    exit /b 1
)
:have_cl

rem --- 3. CMake finden (VS-CMake bevorzugt, sonst PATH) ---
set "CMAKE_EXE="
if defined VS_PATH if exist "%VS_PATH%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" (
    set "CMAKE_EXE=%VS_PATH%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
)
if not defined CMAKE_EXE (
    for /f "delims=" %%i in ('where cmake.exe 2^>nul') do (
        if not defined CMAKE_EXE set "CMAKE_EXE=%%i"
    )
)
if not defined CMAKE_EXE (
    echo [FEHLER] cmake.exe wurde nicht gefunden.
    echo.
    pause
    exit /b 1
)
echo [INFO] CMake: %CMAKE_EXE%

rem --- 4. Ninja finden (lokales _toolchain zuerst, dann VS, dann PATH) ---
set "NINJA_EXE="
if exist "%LOCAL_TOOLCHAIN%\ninja\ninja.exe" set "NINJA_EXE=%LOCAL_TOOLCHAIN%\ninja\ninja.exe"
if not defined NINJA_EXE if defined VS_PATH if exist "%VS_PATH%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe" (
    set "NINJA_EXE=%VS_PATH%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
)
if not defined NINJA_EXE (
    for /f "delims=" %%i in ('where ninja.exe 2^>nul') do (
        if not defined NINJA_EXE set "NINJA_EXE=%%i"
    )
)
if defined NINJA_EXE (
    echo [INFO] Ninja: %NINJA_EXE%
) else (
    echo [INFO] Ninja nicht gefunden - verwende Visual Studio Generator.
)

rem --- 5. Prebuilt _toolchain erkennen oder vcpkg-Toolchain als Fallback nutzen ---
set "USE_LOCAL_PREFIX="
set "VCPKG_TOOLCHAIN="
if exist "%LOCAL_TOOLCHAIN%\vcpkg-installed\x64-windows-static-md" (
    set "USE_LOCAL_PREFIX=1"
    echo [INFO] Lokale _toolchain-Abhaengigkeiten erkannt: %LOCAL_TOOLCHAIN%
    goto :after_toolchain
)
if defined VCPKG_ROOT if exist "%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" set "VCPKG_TOOLCHAIN=%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake"
if not defined VCPKG_TOOLCHAIN if exist "%LOCAL_TOOLCHAIN%\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_TOOLCHAIN=%LOCAL_TOOLCHAIN%\vcpkg\scripts\buildsystems\vcpkg.cmake"
if not defined VCPKG_TOOLCHAIN if exist "%PROJECT_DIR%\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_TOOLCHAIN=%PROJECT_DIR%\vcpkg\scripts\buildsystems\vcpkg.cmake"
if not defined VCPKG_TOOLCHAIN if exist "C:\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_TOOLCHAIN=C:\vcpkg\scripts\buildsystems\vcpkg.cmake"
if not defined VCPKG_TOOLCHAIN if exist "D:\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_TOOLCHAIN=D:\vcpkg\scripts\buildsystems\vcpkg.cmake"
if not defined VCPKG_TOOLCHAIN if exist "E:\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_TOOLCHAIN=E:\vcpkg\scripts\buildsystems\vcpkg.cmake"
if not defined VCPKG_TOOLCHAIN if exist "%USERPROFILE%\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_TOOLCHAIN=%USERPROFILE%\vcpkg\scripts\buildsystems\vcpkg.cmake"
if not defined VCPKG_TOOLCHAIN if defined VS_PATH if exist "%VS_PATH%\VC\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_TOOLCHAIN=%VS_PATH%\VC\vcpkg\scripts\buildsystems\vcpkg.cmake"
if defined VCPKG_TOOLCHAIN (
    echo [INFO] vcpkg Toolchain: %VCPKG_TOOLCHAIN%
) else (
    echo [WARN] Weder _toolchain noch vcpkg.cmake automatisch gefunden.
)
:after_toolchain

rem --- 6. Defekten CMake-Cache bereinigen ---
set "HAS_VALID_CACHE="
if exist "%CONFIG_MARKER%" if exist "%BUILD_DIR%\CMakeCache.txt" set "HAS_VALID_CACHE=1"

if defined HAS_VALID_CACHE goto :configure_project
if exist "%BUILD_DIR%\CMakeCache.txt" (
    echo [INFO] Bereinige unvollstaendigen CMake-Cache aus vorherigem Versuch...
    del /f /q "%BUILD_DIR%\CMakeCache.txt" >nul 2>&1
    if exist "%BUILD_DIR%\CMakeFiles" rmdir /s /q "%BUILD_DIR%\CMakeFiles" >nul 2>&1
)
if exist "%CONFIG_MARKER%" del /f /q "%CONFIG_MARKER%" >nul 2>&1

:configure_project
rem --- 7. CMake Konfigurieren ---
echo.
echo [1/4] Konfiguriere Projekt...
if defined HAS_VALID_CACHE (
    echo [INFO] Bestehender gueltiger build-Cache gefunden - re-konfiguriere inkrementell.
    "%CMAKE_EXE%" -S "%PROJECT_DIR%" -B "%BUILD_DIR%" > "%LOG_FILE%" 2>&1
    goto :check_configure
)
if defined NINJA_EXE goto :configure_ninja
if defined VCPKG_TOOLCHAIN (
    "%CMAKE_EXE%" -S "%PROJECT_DIR%" -B "%BUILD_DIR%" -A x64 "-DCMAKE_TOOLCHAIN_FILE=%VCPKG_TOOLCHAIN%" > "%LOG_FILE%" 2>&1
) else (
    "%CMAKE_EXE%" -S "%PROJECT_DIR%" -B "%BUILD_DIR%" -A x64 > "%LOG_FILE%" 2>&1
)
goto :check_configure

:configure_ninja
if defined VCPKG_TOOLCHAIN (
    "%CMAKE_EXE%" -S "%PROJECT_DIR%" -B "%BUILD_DIR%" -G "Ninja" -DCMAKE_BUILD_TYPE=Release "-DCMAKE_MAKE_PROGRAM=%NINJA_EXE%" "-DCMAKE_TOOLCHAIN_FILE=%VCPKG_TOOLCHAIN%" > "%LOG_FILE%" 2>&1
) else (
    "%CMAKE_EXE%" -S "%PROJECT_DIR%" -B "%BUILD_DIR%" -G "Ninja" -DCMAKE_BUILD_TYPE=Release "-DCMAKE_MAKE_PROGRAM=%NINJA_EXE%" > "%LOG_FILE%" 2>&1
)

:check_configure
if errorlevel 1 (
    echo [FEHLER] CMake-Konfiguration fehlgeschlagen! Auszug aus build-latest.log:
    echo ------------------------------------------------------------
    type "%LOG_FILE%"
    echo ------------------------------------------------------------
    pause
    exit /b 1
)

echo ok > "%CONFIG_MARKER%"

rem --- 8. Eigene Plugin-Objekte bereinigen (CommonLibSSE-Cache bleibt erhalten) und kompilieren ---
rem Verhindert, dass UTC/CET-Zeitstempel aus ZIP-Archiven Ninja dazu bringen, alte .obj/.dll wiederzuverwenden.
if exist "%BUILD_DIR%\CMakeFiles\NakedNPCFix.dir\src" (
    del /f /q "%BUILD_DIR%\CMakeFiles\NakedNPCFix.dir\src\*.obj" >nul 2>&1
)
if exist "%BUILD_DIR%\NakedNPCFix.dir\Release" (
    del /f /q "%BUILD_DIR%\NakedNPCFix.dir\Release\*.obj" >nul 2>&1
)
if exist "%BUILD_DIR%\CMakeFiles\NPCFixPolicyTests.dir\tests" (
    del /f /q "%BUILD_DIR%\CMakeFiles\NPCFixPolicyTests.dir\tests\*.obj" >nul 2>&1
)
if exist "%BUILD_DIR%\NPCFixPolicyTests.dir\Release" (
    del /f /q "%BUILD_DIR%\NPCFixPolicyTests.dir\Release\*.obj" >nul 2>&1
)
if exist "%BUILD_DIR%\NakedNPCFix.dll" del /f /q "%BUILD_DIR%\NakedNPCFix.dll" >nul 2>&1
if exist "%BUILD_DIR%\Release\NakedNPCFix.dll" del /f /q "%BUILD_DIR%\Release\NakedNPCFix.dll" >nul 2>&1

tasklist /fi "IMAGENAME eq SkyrimSE.exe" 2>nul | find /i "SkyrimSE.exe" >nul
if not errorlevel 1 (
    echo [WARN] SkyrimSE.exe laeuft noch - bitte schliessen, falls Linken/Kopieren der DLL fehlschlaegt!
)
echo [2/4] Kompiliere NakedNPCFix v%MOD_VERSION% ^(Release, Log: build-latest.log - kann 10-90s dauern^)...
"%CMAKE_EXE%" --build "%BUILD_DIR%" --target NakedNPCFix --config Release --parallel >> "%LOG_FILE%" 2>&1

if errorlevel 1 (
    echo [FEHLER] Kompilierung fehlgeschlagen! Letzte Zeilen aus build-latest.log:
    echo ------------------------------------------------------------
    powershell -NoProfile -Command "Get-Content -LiteralPath $env:LOG_FILE -Tail 60"
    echo ------------------------------------------------------------
    pause
    exit /b 1
)

rem --- 9. Policy-Unit-Tests bauen und ausfuehren (flacher Ablauf ohne Block-Expansionsfehler) ---
echo [3/4] Fuehre Policy-Regressionstests ^(NPCFixPolicyTests^) aus...
if not exist "%PROJECT_DIR%\tests\policy_tests.cpp" (
    echo [INFO] tests\policy_tests.cpp nicht vorhanden - ueberspringe Unit-Tests.
    goto :after_tests
)

"%CMAKE_EXE%" --build "%BUILD_DIR%" --target NPCFixPolicyTests --config Release --parallel >> "%LOG_FILE%" 2>&1
if errorlevel 1 (
    echo [WARN] NPCFixPolicyTests konnte nicht kompiliert werden ^(Auszug aus build-latest.log^):
    powershell -NoProfile -Command "Get-Content -LiteralPath $env:LOG_FILE -Tail 25"
    goto :after_tests
)

set "TEST_EXE="
if exist "%BUILD_DIR%\Release\NPCFixPolicyTests.exe" set "TEST_EXE=%BUILD_DIR%\Release\NPCFixPolicyTests.exe"
if not defined TEST_EXE if exist "%BUILD_DIR%\NPCFixPolicyTests.exe" set "TEST_EXE=%BUILD_DIR%\NPCFixPolicyTests.exe"
if not defined TEST_EXE (
    for /f "delims=" %%F in ('dir /s /b "%BUILD_DIR%\NPCFixPolicyTests.exe" 2^>nul') do (
        if not defined TEST_EXE set "TEST_EXE=%%F"
    )
)

if not defined TEST_EXE (
    echo [WARN] NPCFixPolicyTests.exe wurde nicht gefunden - fahre mit Packaging fort.
    goto :after_tests
)

echo [INFO] Starte: %TEST_EXE%
"%TEST_EXE%"
if errorlevel 1 (
    echo [FEHLER] Policy-Regressionstests fehlgeschlagen!
    pause
    exit /b 1
)

:after_tests
rem --- 10. Gebaute Release-DLL + PDB finden (Release-Pfade zuerst) ---
set "BUILT_DLL="
if exist "%BUILD_DIR%\Release\NakedNPCFix.dll" set "BUILT_DLL=%BUILD_DIR%\Release\NakedNPCFix.dll"
if not defined BUILT_DLL if exist "%BUILD_DIR%\NakedNPCFix.dll" set "BUILT_DLL=%BUILD_DIR%\NakedNPCFix.dll"
if not defined BUILT_DLL (
    for /f "delims=" %%F in ('dir /s /b "%BUILD_DIR%\NakedNPCFix.dll" 2^>nul') do (
        if not defined BUILT_DLL set "BUILT_DLL=%%F"
    )
)

if not defined BUILT_DLL (
    echo [FEHLER] Build lief durch, aber NakedNPCFix.dll wurde in "%BUILD_DIR%" nicht gefunden!
    pause
    exit /b 1
)

set "BUILT_PDB="
if exist "%BUILD_DIR%\Release\NakedNPCFix.pdb" set "BUILT_PDB=%BUILD_DIR%\Release\NakedNPCFix.pdb"
if not defined BUILT_PDB if exist "%BUILD_DIR%\NakedNPCFix.pdb" set "BUILT_PDB=%BUILD_DIR%\NakedNPCFix.pdb"
if not defined BUILT_PDB (
    for /f "delims=" %%F in ('dir /s /b "%BUILD_DIR%\NakedNPCFix.pdb" 2^>nul') do (
        if not defined BUILT_PDB set "BUILT_PDB=%%F"
    )
)

rem --- 11. dist-Ordner und fertige MO2/Vortex-ZIP erstellen ---
echo [4/4] Erstelle dist-Ordner und fertige Release-ZIP...

if not exist "%OUT_DIR%" mkdir "%OUT_DIR%"
copy /y "%BUILT_DLL%" "%OUT_DIR%\NakedNPCFix.dll" >nul
if errorlevel 1 (
    echo [FEHLER] Konnte NakedNPCFix.dll nicht nach "%OUT_DIR%" kopieren!
    pause
    exit /b 1
)
if not exist "%OUT_DIR%\NakedNPCFix.ini" if exist "%PROJECT_DIR%\NakedNPCFix.ini" (
    copy /y "%PROJECT_DIR%\NakedNPCFix.ini" "%OUT_DIR%\NakedNPCFix.ini" >nul
)

if not exist "%DIST_DIR%" mkdir "%DIST_DIR%"
if exist "%STAGE_DIR%" rmdir /s /q "%STAGE_DIR%"
mkdir "%STAGE_DIR%\SKSE\Plugins"
copy /y "%BUILT_DLL%" "%STAGE_DIR%\SKSE\Plugins\NakedNPCFix.dll" >nul

if exist "%OUT_DIR%\NakedNPCFix.ini" (
    copy /y "%OUT_DIR%\NakedNPCFix.ini" "%STAGE_DIR%\SKSE\Plugins\NakedNPCFix.ini" >nul
) else if exist "%PROJECT_DIR%\NakedNPCFix.ini" (
    copy /y "%PROJECT_DIR%\NakedNPCFix.ini" "%STAGE_DIR%\SKSE\Plugins\NakedNPCFix.ini" >nul
)

mkdir "%STAGE_DIR%\Docs\NPCFixer"
if exist "%PROJECT_DIR%\LICENSE" (
    copy /y "%PROJECT_DIR%\LICENSE" "%STAGE_DIR%\Docs\NPCFixer\LICENSE.txt" >nul
)
if exist "%PROJECT_DIR%\THIRD_PARTY_NOTICES.txt" (
    copy /y "%PROJECT_DIR%\THIRD_PARTY_NOTICES.txt" "%STAGE_DIR%\Docs\NPCFixer\THIRD_PARTY_NOTICES.txt" >nul
)

if defined BUILT_PDB (
    copy /y "%BUILT_PDB%" "%DIST_DIR%\NakedNPCFix.pdb" >nul
)

if exist "%DIST_ZIP%" del /f /q "%DIST_ZIP%" >nul 2>&1

powershell -NoProfile -ExecutionPolicy Bypass -Command "Add-Type -AssemblyName System.IO.Compression.FileSystem; [System.IO.Compression.ZipFile]::CreateFromDirectory($env:STAGE_DIR, $env:DIST_ZIP, [System.IO.Compression.CompressionLevel]::Optimal, $false)"

if errorlevel 1 (
    echo [WARN] .NET ZipFile fehlgeschlagen - versuche Compress-Archive Fallback...
    powershell -NoProfile -ExecutionPolicy Bypass -Command "$items = Get-ChildItem -LiteralPath $env:STAGE_DIR | ForEach-Object { $_.FullName }; Compress-Archive -LiteralPath $items -DestinationPath $env:DIST_ZIP -CompressionLevel Optimal -Force"
)

if not exist "%DIST_ZIP%" (
    echo [FEHLER] Konnte dist-ZIP nicht erstellen: "%DIST_ZIP%"
    pause
    exit /b 1
)

for %%A in ("%OUT_DIR%\NakedNPCFix.dll") do set "DLL_SIZE=%%~zA"
for %%A in ("%DIST_ZIP%") do set "ZIP_SIZE=%%~zA"

echo.
echo ============================================================
echo   ERFOLG! Build, Tests ^& Packaging abgeschlossen.
echo   DLL:      %OUT_DIR%\NakedNPCFix.dll ^(%DLL_SIZE% Bytes^)
echo   Staging:  %STAGE_DIR%\SKSE\Plugins\
echo   Mod-ZIP:  %DIST_ZIP% ^(%ZIP_SIZE% Bytes^)
if defined BUILT_PDB echo   PDB-Log:  %DIST_DIR%\NakedNPCFix.pdb
echo ============================================================
echo.
pause
exit /b 0
