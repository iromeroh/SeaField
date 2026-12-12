@echo off
rem Install SeaField into the game (game must be closed). See tools\mod.py.
python "%~dp0tools\mod.py" install %*
if "%~1"=="" pause
