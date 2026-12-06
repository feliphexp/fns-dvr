@echo off
setlocal
cd /d "%~dp0"
set CHERE_INVOKING=1
"C:\devkitPro\msys2\usr\bin\bash.exe" -l -c "make -j4"
if errorlevel 1 (
    echo.
    echo [ERRO] Falha na compilacao.
    pause
    exit /b 1
)
echo.
echo [OK] fns-dvr.nro compilado com sucesso!
pause
