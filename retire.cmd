@echo off
rem Remove PlayerDiving from the game, keeping the INI and log in backups\ (game must be closed). See tools\mod.py.
python "%~dp0tools\mod.py" retire %*
if "%~1"=="" pause
