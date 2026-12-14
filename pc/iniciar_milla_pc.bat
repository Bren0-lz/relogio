@echo off
rem Inicia o milla_pc sem janela. Log em milla_pc.log nesta pasta.
rem Para iniciar com o Windows: Win+R, shell:startup, e ponha um atalho deste arquivo lá.
cd /d "%~dp0"
start "" pythonw "%~dp0milla_pc.py"
