@echo off
cd /d "%~dp0"
echo Building YouTube Clone (NovaCPP) with TDM-GCC...
C:\TDM-GCC-64\bin\g++.exe -std=c++17 -O2 -D_WIN32_WINNT=0x0A00 -Wall -Wno-unused-parameter -Wno-unknown-pragmas -I . -I novacpp src\main.cpp src\frontend\App.cpp src\backend\Database.cpp src\backend\Auth.cpp src\backend\YouTubeService.cpp build_sqlite3.o -o YouTubeClone.exe -Wl,--allow-multiple-definition -lws2_32 -lwinhttp -lbcrypt -lpthread
if errorlevel 1 exit /b 1
echo Starting server on http://localhost:8080 ...
YouTubeClone.exe
