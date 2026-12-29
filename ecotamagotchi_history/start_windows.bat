@echo off
cd /d "%~dp0"
if not exist ".venv\Scripts\python.exe" (
  py -m venv .venv
  call .venv\Scripts\activate
  py -m pip install -r requirements.txt
)
call .venv\Scripts\activate
py app.py
pause
