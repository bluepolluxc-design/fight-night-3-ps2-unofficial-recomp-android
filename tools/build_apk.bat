@echo off
rem _android_test3.bat - packing script. Packs the game for Android into an app (run _android_game.bat first).
setlocal
title Packing the Android app
set WORK=C:\Projects\game-files\FightNight3\work
set OUT=%WORK%\android_test3.txt
set SRC=C:\Projects\fnr3-android\test3
set B=%SRC%\build
set SDK=%LOCALAPPDATA%\Android\Sdk
set NDK=%SDK%\ndk\28.2.13676358
set BT=%SDK%\build-tools\36.0.0
set PLATFORM=%SDK%\platforms\android-37.0\android.jar
set ZIP=%TEMP%\android-ndk-r28c-windows.zip
echo started %DATE% %TIME% > "%OUT%"
if not exist "%NDK%\source.properties" (echo STEP FAILED no ndk >> "%OUT%" & goto bad)
echo   Building the test app...
if exist "%B%" rmdir /s /q "%B%"
mkdir "%B%\classes" "%B%\dex" "%B%\so\lib\arm64-v8a"
echo --- c++ >> "%OUT%"
call "%NDK%\toolchains\llvm\prebuilt\windows-x86_64\bin\aarch64-linux-android26-clang++.cmd" -std=c++20 -O2 -shared -fPIC -static-libstdc++ -s -o "%B%\so\lib\arm64-v8a\libporttest.so" "%SRC%\porttest.cpp" -lGLESv3 >> "%OUT%" 2>&1
if errorlevel 1 (echo STEP FAILED c++ >> "%OUT%" & goto bad)
rem The game itself. The full file stays in the build folder, for reading crash reports.
set GAME=C:\Projects\PS2Recomp\out\android\ps2xRuntime\libps2EntryRunner.so
if not exist "%GAME%" (echo STEP FAILED no game >> "%OUT%" & goto bad)
"%NDK%\toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-strip.exe" --strip-unneeded -o "%B%\so\lib\arm64-v8a\libps2EntryRunner.so" "%GAME%" >> "%OUT%" 2>&1
if errorlevel 1 (echo STEP FAILED strip >> "%OUT%" & goto bad)
for %%F in ("%GAME%" "%B%\so\lib\arm64-v8a\libps2EntryRunner.so") do echo %%~zF %%F >> "%OUT%"
"%NDK%\toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-readelf.exe" -d "%B%\so\lib\arm64-v8a\libps2EntryRunner.so" | findstr NEEDED >> "%OUT%"
"%NDK%\toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-nm.exe" -D --defined-only "%B%\so\lib\arm64-v8a\libps2EntryRunner.so" | findstr ANativeActivity >> "%OUT%"
echo --- java >> "%OUT%"
"%JAVA_HOME%\bin\javac.exe" -Xlint:-options --release 11 -cp "%PLATFORM%" -d "%B%\classes" "%SRC%\MainActivity.java" "%SRC%\GameActivity.java" >> "%OUT%" 2>&1
if errorlevel 1 (echo STEP FAILED java >> "%OUT%" & goto bad)
"%JAVA_HOME%\bin\jar.exe" --create --file "%B%\classes.jar" -C "%B%\classes" . >> "%OUT%" 2>&1
echo --- d8 >> "%OUT%"
call "%BT%\d8.bat" --release --min-api 26 --lib "%PLATFORM%" --output "%B%\dex" "%B%\classes.jar" >> "%OUT%" 2>&1
if not exist "%B%\dex\classes.dex" (echo STEP FAILED d8 >> "%OUT%" & goto bad)
echo --- package >> "%OUT%"
"%BT%\aapt2.exe" compile --dir "%SRC%\res" -o "%B%\res.zip" >> "%OUT%" 2>&1
if errorlevel 1 (echo STEP FAILED icon >> "%OUT%" & goto bad)
"%BT%\aapt2.exe" link -I "%PLATFORM%" --manifest "%SRC%\AndroidManifest.xml" -o "%B%\base.apk" "%B%\res.zip" >> "%OUT%" 2>&1
if errorlevel 1 (echo STEP FAILED aapt2 >> "%OUT%" & goto bad)
"%JAVA_HOME%\bin\jar.exe" --update --no-manifest --file "%B%\base.apk" -C "%B%\dex" classes.dex -C "%B%\so" lib >> "%OUT%" 2>&1
if errorlevel 1 (echo STEP FAILED add files >> "%OUT%" & goto bad)
"%BT%\zipalign.exe" -f 4 "%B%\base.apk" "%B%\aligned.apk" >> "%OUT%" 2>&1
if errorlevel 1 (echo STEP FAILED zipalign >> "%OUT%" & goto bad)
rem Android only installs signed apps. This is an ordinary test key that stays on this laptop.
set KEY=C:\path\to\your-key.jks
if not exist "%KEY%" "%JAVA_HOME%\bin\keytool.exe" -genkeypair -keystore "%KEY%" -storepass YOUR_PASSWORD -keypass YOUR_PASSWORD -alias test -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Port Test" >> "%OUT%" 2>&1
echo --- sign >> "%OUT%"
call "%BT%\apksigner.bat" sign --ks "%KEY%" --ks-pass pass:YOUR_PASSWORD --key-pass pass:YOUR_PASSWORD --out "%SRC%\PortTest3.apk" "%B%\aligned.apk" >> "%OUT%" 2>&1
if not exist "%SRC%\PortTest3.apk" (echo STEP FAILED sign >> "%OUT%" & goto bad)
call "%BT%\apksigner.bat" verify --verbose "%SRC%\PortTest3.apk" >> "%OUT%" 2>&1
if errorlevel 1 (echo STEP FAILED verify >> "%OUT%" & goto bad)
for %%F in ("%SRC%\PortTest3.apk") do echo %%~zF %%F >> "%OUT%"
echo APK READY %TIME% >> "%OUT%"
echo.
echo   Done. The test app is ready.
timeout /t 5 >nul
exit /b 0
:bad
echo.
echo   A step failed. Claude can read what happened, you can close this window.
timeout /t 20 >nul
exit /b 1
