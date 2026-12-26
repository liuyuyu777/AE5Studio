@echo off
setlocal
cd /d "%~dp0"
where python >nul 2>nul
if errorlevel 1 (
  echo Python 3 not found. Install Python 3 with tkinter, then rerun.
  pause
  exit /b 1
)
python -c "import PIL" >nul 2>nul
if errorlevel 1 (
  echo Installing Pillow ...
  python -m pip install -i https://pypi.tuna.tsinghua.edu.cn/simple pillow
)
start "" python "AE5Studio.py" %*
