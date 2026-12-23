@echo off
rem _android_game.bat - build script. Builds the game for Android. The first time takes long (about 100,000 converted files).
setlocal
title Building the game for Android - please leave this window open
set WORK=C:\Projects\game-files\FightNight3\work
set OUT=%WORK%\android_game.txt
set SDK=%LOCALAPPDATA%\Android\Sdk
set NDK=%SDK%\ndk\28.2.13676358
set BUILD=C:\Projects\PS2Recomp\out\android
echo started %DATE% %TIME% > "%OUT%"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
rem Preparing takes 10 minutes, so it is only done the first time (ninja repeats it by itself when needed).
if exist "%BUILD%\build.ninja" goto build
cmake -S C:\Projects\PS2Recomp -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
 "-DCMAKE_TOOLCHAIN_FILE=%NDK%\build\cmake\android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 -DANDROID_STL=c++_static ^
 "-DCMAKE_CXX_FLAGS=-ffp-contract=off -fno-strict-aliasing -fwrapv -fsigned-char -DSSE2NEON_PRECISE_MINMAX=1 -DSSE2NEON_SUPPRESS_WARNINGS -w" ^
 -DPS2X_ENABLE_LTO=OFF -DPS2X_ENABLE_SCCACHE=OFF -DPS2X_ENABLE_DEBUG_UI=OFF -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_RUNTIME_LOGS=OFF -DPS2X_ENABLE_IOP_RPC_TRACE=OFF ^
 -DFETCHCONTENT_SOURCE_DIR_RAYLIB=C:/Projects/PS2Recomp/out/dev/_deps/raylib-src -DFETCHCONTENT_SOURCE_DIR_SSE2NEON=C:/Projects/fnr3-android/sse2neon > "%WORK%\android_configure.log" 2>&1
if errorlevel 1 (echo STEP FAILED configure >> "%OUT%" & goto end)
echo configured %TIME% >> "%OUT%"
:build
rem Two processor threads stay free so the laptop does not freeze.
cmake --build "%BUILD%" --target ps2EntryRunner -j 10 -- -k 0 > "%WORK%\android_build.log" 2>&1
echo build result %ERRORLEVEL% %TIME% >> "%OUT%"
:end
echo finished %DATE% %TIME% >> "%OUT%"
timeout /t 10 >nul
