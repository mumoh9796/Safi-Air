@echo off
REM One-click Safi-Air server for Windows: venv -> install -> .env -> run.
cd /d "%~dp0server"
if not exist .venv (
  echo Creating the Python environment...
  python -m venv .venv || (echo Python 3.10+ is needed: https://www.python.org/downloads/ & pause & exit /b 1)
)
call .venv\Scripts\activate.bat
python -m pip install --quiet --disable-pip-version-check -r requirements.txt
if not exist .env (
  copy .env.example .env >nul
  echo Created server\.env - put the API key from your teammate in it.
)
python app.py
pause
