@echo off
rem Run a player_diving Ghidra script read-only against our own analysed Starfield 1.16.244 project
rem (built by analyze_exe.cmd; PyField's project DB is unreadable).
rem   run_ghidra.cmd <Script.java> <out.txt> [args...]
rem Ghidra rejects project paths containing "..", so paths are absolute.
setlocal
set "HERE=%~dp0"
set "RE=C:\shared\Starfield\PyField\re"
set "WORK=C:\shared\Starfield\player_diving\research\work"
set "MAXMEM=10G"
call "%RE%\tools\ghidra_12.1.4_PUBLIC\support\analyzeHeadless.bat" "%WORK%\project" Starfield ^
  -process Starfield-1.16.244.exe -noanalysis -readOnly ^
  -scriptPath "%HERE%ghidra_scripts" ^
  -postScript %*
