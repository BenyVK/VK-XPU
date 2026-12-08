@echo off
rem VK-XPU build script - needs MinGW-w64 / TDM-GCC 64-bit (g++ and windres in PATH).
rem Produces BOTH VK-XPU.exe and a self-contained Setup.exe (the program is embedded in it).
windres app.rc -O coff -o app_res.o || goto :err
g++ -std=gnu++14 -O2 main.cpp app_res.o -o VK-XPU.exe -mwindows -static -static-libgcc -static-libstdc++ -lgdi32 -luser32 -liphlpapi -ladvapi32 -lshell32 || goto :err
echo Built VK-XPU.exe

rem --- installer: embed the fresh VK-XPU.exe into Setup.exe ---
windres setup.rc -O coff -o setup_res.o || goto :err
g++ -std=gnu++14 -O2 setup.cpp setup_res.o -o Setup.exe -mwindows -static -static-libgcc -static-libstdc++ -luser32 -ladvapi32 -lshell32 || goto :err
echo Built Setup.exe  (this single file installs VK-XPU)
echo.
echo (Add -DVKXPU_NO_ETW to the first g++ line if your headers lack evntrace.h; FPS capture is then disabled.)
goto :eof
:err
echo BUILD FAILED
exit /b 1
