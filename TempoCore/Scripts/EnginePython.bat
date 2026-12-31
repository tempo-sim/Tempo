@echo off
REM Copyright Tempo Simulation, LLC. All Rights Reserved

REM Runs the Python that ships with Unreal: EnginePython.bat <EngineDir> <arguments for Python>
REM Plugins' pre-build steps go through this because the interpreter's path depends on the engine version.
REM See FindEnginePython.sh. A pre-build step must invoke this with "call", or the steps after it won't run.

setlocal

set "PYTHON_EXE=%~1\Binaries\ThirdParty\Python3\Win64\python.exe"
set "PYTHON_VERSIONS=%~1\Source\ThirdParty\Python3\PythonVersions.bat"
if not exist "%PYTHON_VERSIONS%" goto FoundPython
REM Sets PYTHON_EXE.
call "%PYTHON_VERSIONS%" Win64
if errorlevel 1 exit /b 1
:FoundPython

if not exist "%PYTHON_EXE%" (
    echo EnginePython.bat: Unreal's Python was not found at "%PYTHON_EXE%" 1>&2
    exit /b 1
)

REM %* ignores shift, and there can be more arguments than %1 to %9 reach.
set "PYTHON_ARGS="
:NextArg
shift
if "%~1"=="" goto RunPython
set PYTHON_ARGS=%PYTHON_ARGS% %1
goto NextArg

:RunPython
"%PYTHON_EXE%" %PYTHON_ARGS%
exit /b %errorlevel%
