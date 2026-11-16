@echo off
rem Build player_diving's own Ghidra project from PyField's copy of Starfield 1.16.244 (PyField's project DB is
rem unreadable: header zeroed since 2026-10-17). Takes ~45 min. Labels come from PyField's Address Library CSV.
setlocal
set "RE=C:\shared\Starfield\PyField\re"
set "WORK=C:\shared\Starfield\player_diving\research\work"
set "MAXMEM=10G"
if not exist "%WORK%\project" mkdir "%WORK%\project"
call "%RE%\tools\ghidra_12.1.4_PUBLIC\support\analyzeHeadless.bat" "%WORK%\project" Starfield ^
  -import "%RE%\work\bin\Starfield-1.16.244.exe" ^
  -scriptPath "%RE%\ghidra_scripts" ^
  -preScript ApplyLabels.java "%RE%\work\labels-1-16-244-0.csv" ^
  -analysisTimeoutPerFile 86400 ^
  -log "%WORK%\analysis.log" -scriptlog "%WORK%\scripts.log"
