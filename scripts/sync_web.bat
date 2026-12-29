@echo off
@REM .\scripts\sync_web.bat release-v6.0.3 D:\Jenkins\workspace\Community 
set "web_tag_file=%cd%\web_sync_tag"
if [%1]==[] (
    set web_branch=release-0615
)  else (
    set web_branch=%1
)
if [%2]==[] (
    set "web_root=%cd%\Community"
) else (
    set "web_root=%~2"
)
set "cp_source=%cd%"
echo web_root=%web_root%
echo cp_source=%cp_source%
if not exist "%web_root%" (
    echo %web_root% not exist
    exit /b 1
)

@REM 定义源目录和目标目录
set "sync_target_dir=%cp_source%\resources\web\homepage"
:READ_WEB_REPO_NUM
@REM read web repo version
set "WEB_TAG_NUM="
if exist "%web_tag_file%" set /p WEB_TAG_NUM=<"%web_tag_file%"
if "%WEB_TAG_NUM%"=="" (
    set WEB_TAG_NUM=0
)

:CP_RESET
echo CP_RESET



:WEB_REPO
@REM web repo start
echo WEB_REPO start
echo curwebdir=%web_root%
cd /d "%web_root%" || exit /b 1
set "web_root=%cd%"
set "sync_source_dir=%web_root%\Community\dist"

REM 获取 git rev-list 的输出
set "GIT_COUNT="
for /f "tokens=*" %%i in ('git rev-list HEAD --count') do set GIT_COUNT=%%i
if not defined GIT_COUNT exit /b 1
@REM get web git count
echo Git count: %GIT_COUNT%
echo Web tag num: %WEB_TAG_NUM%

echo Installing Web dependencies
if %GIT_COUNT% neq %WEB_TAG_NUM% (
    cd /d "%web_root%\Community" || exit /b 1
    call npm install --include=dev || exit /b 1
)
for %%P in (shared DMgr SendToPrinterPage) do (
    cd /d "%web_root%\%%P" || exit /b 1
    call npm install --include=dev || exit /b 1
)
cd /d "%web_root%\FilamentManager" || exit /b 1
call npm ci --include=dev || exit /b 1

echo Running Web unit tests
call npm --prefix "%web_root%\shared" test || exit /b 1
call npm --prefix "%web_root%\DMgr" test || exit /b 1
call npm --prefix "%web_root%\SendToPrinterPage" test || exit /b 1
call npm --prefix "%web_root%\FilamentManager" test || exit /b 1

if %GIT_COUNT% equ %WEB_TAG_NUM% (
    echo Count is equal to %WEB_TAG_NUM%, need not to run web build.
    goto SYNC_WEB
) else (
    echo Count is not equal to %WEB_TAG_NUM%
    goto RUN_WEB_TOOL
)

:RUN_WEB_TOOL
@REM run web build
cd /d "%web_root%\Community" || exit /b 1
rmdir /s /q "%sync_source_dir%"
call npm run po2json || exit /b 1
call npm run build-win || exit /b 1
echo Community build finished

rem copy start
:SYNC_WEB
echo SYNC_WEB Start
if not exist "%sync_source_dir%" (
    echo %sync_source_dir% not exist
    exit /b 1
)
echo copy start
del "%sync_target_dir%\assets\*.js" /s /q
del "%sync_target_dir%\assets\*.css" /s /q
xcopy "%sync_source_dir%\*" "%sync_target_dir%\" /s /e /y || exit /b 1
echo  copy end

:END

:RUN_WEB_TOOL2
@REM run DMgr web build
set "sync_source_dir=%web_root%\DMgr\dist"
set "sync_target_dir=%cp_source%\resources\web\deviceMgr"
cd /d "%web_root%\DMgr" || exit /b 1
rmdir /s /q "%sync_source_dir%"
call npm run po2json || exit /b 1
call npm run build || exit /b 1
echo npm run build end

rem copy start
:SYNC_WEB2
echo SYNC_WEB Start

if not exist "%sync_source_dir%" (
    echo %sync_source_dir% not exist
    exit /b 1
)
echo copy start
del "%sync_target_dir%\assets\*.js" /s /q
xcopy "%sync_source_dir%\*" "%sync_target_dir%\" /s /e /y || exit /b 1
echo  copy end

:END

:RUN_WEB_TOOL3
@REM run DMgr web build
set "sync_source_dir=%web_root%\SendToPrinterPage\dist"
set "sync_target_dir=%cp_source%\resources\web\sendToPrinterPage"
cd /d "%web_root%\SendToPrinterPage" || exit /b 1
rmdir /s /q "%sync_source_dir%"
call npm run po2json || exit /b 1
call npm run build || exit /b 1
echo npm run build end

rem copy start
:SYNC_WEB3
echo SYNC_WEB Start

if not exist "%sync_source_dir%" (
    echo %sync_source_dir% not exist
    exit /b 1
)
echo copy start
del "%sync_target_dir%\assets\*.js" /s /q
xcopy "%sync_source_dir%\*" "%sync_target_dir%\" /s /e /y || exit /b 1
echo  copy end

:END

@REM Build and stage the independent filament library WebView.
:SYNC_FILAMENT_WEB
set "sync_source_dir=%web_root%\FilamentManager\dist"
set "sync_target_dir=%cp_source%\resources\web\filamentManager"
cd /d "%web_root%\FilamentManager"
if errorlevel 1 exit /b 1
call npm run po2json || exit /b 1
call npm run build || exit /b 1

if not exist "%sync_source_dir%\index.html" (
    echo %sync_source_dir%\index.html not exist
    exit /b 1
)
if not exist "%sync_target_dir%" mkdir "%sync_target_dir%" || exit /b 1
if exist "%sync_target_dir%\assets" (
    del "%sync_target_dir%\assets\*.js" /s /q
    del "%sync_target_dir%\assets\*.css" /s /q
)
xcopy "%sync_source_dir%\*" "%sync_target_dir%\" /s /e /y || exit /b 1

>"%web_tag_file%" echo %GIT_COUNT%|| exit /b 1
cd /d "%cp_source%"
echo web sync end



