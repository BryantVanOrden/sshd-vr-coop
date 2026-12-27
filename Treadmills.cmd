@echo off
rem Reads the KAT treadmills on this PC and sends each headset its player's walking (sshd\docs\treadmill-link.md). Leave the window open while you play.
title Treadmills for the headsets
cd /d "%~dp0"
if not exist build\treadmill_link\treadmill_link.exe (echo The program is not built yet: bash sshd/tools/build_treadmill_link.sh & pause & exit /b 1)
build\treadmill_link\treadmill_link.exe %*
pause
