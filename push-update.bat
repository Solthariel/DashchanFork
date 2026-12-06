@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem Одним кликом: заливает изменения в GitHub и выпускает релиз версии из build.gradle.
rem Ничего вводить не нужно. Нужен только Git for Windows: https://git-scm.com/download/win
set "REPO_URL=https://github.com/Solthariel/DashchanFork.git"
set "GIT_NAME=Solthariel"
set "GIT_EMAIL=Solthariel@users.noreply.github.com"
cd /d "%~dp0"

where git >nul 2>&1 || (echo [ошибка] Git не установлен: https://git-scm.com/download/win & goto :end)

for /f "usebackq tokens=2 delims='" %%v in (`findstr /c:"versionName '" build.gradle`) do set "VERSION=%%v"
if "%VERSION%"=="" (echo [ошибка] не нашёл versionName в build.gradle & goto :end)
echo Версия: %VERSION%

if exist ".git" goto :have_repo
echo Подключаю %REPO_URL% ...
git init -q || goto :fail
git remote add origin "%REPO_URL%" || goto :fail
git fetch -q origin || goto :fail
for /f "tokens=2" %%b in ('git ls-remote --symref origin HEAD ^| findstr /b "ref:"') do set "BRANCH=%%b"
set "BRANCH=%BRANCH:refs/heads/=%"
if "%BRANCH%"=="" (echo [ошибка] не удалось узнать ветку по умолчанию & goto :end)
rem Файлы остаются как есть, история берётся с GitHub: в коммит попадёт только разница
git reset -q "origin/%BRANCH%" || goto :fail
git branch -M "%BRANCH%"
git branch -q -u "origin/%BRANCH%"

:have_repo
rem Без имени и почты git не делает коммит, на новом компьютере их нет
git config user.email >nul 2>&1 || git config user.email "%GIT_EMAIL%"
git config user.name >nul 2>&1 || git config user.name "%GIT_NAME%"
for /f "delims=" %%b in ('git rev-parse --abbrev-ref HEAD') do set "BRANCH=%%b"
echo Ветка: %BRANCH%
echo.

rem Файлы, удалённые из проекта: распаковка архива поверх папки их не удаляет
for %%f in (".github\workflows\labeler.yml" ".github\workflows\pull_request_cr.yml" ".github\labeler.config.yml") do if exist %%f del /q %%f

git add -A || goto :fail
git diff --cached --quiet && (echo Новых изменений нет.) || (
  git status --short
  git commit -q -m "%VERSION%" || goto :fail
)

echo Подтягиваю изменения с GitHub...
git pull -q --rebase origin "%BRANCH%"
if errorlevel 1 (
  git rebase --abort >nul 2>&1
  echo [ошибка] Конфликт с изменениями на GitHub. Коммит сохранён локально, нужен git pull --rebase вручную.
  goto :end
)
git push -q origin "%BRANCH%" || goto :fail
echo Код залит.
echo.

rem Если релиз этой версии уже есть, тег переносится на новый коммит и тот же релиз обновляется:
rem APK и описание заменяются. Для новой версии подними versionCode и versionName в build.gradle.
set "UPDATE_RELEASE="
git ls-remote --exit-code --tags origin "refs/tags/%VERSION%" >nul 2>&1 && set "UPDATE_RELEASE=1"
git tag -f "%VERSION%" >nul || goto :fail
rem Полное имя ref: ветки форка называются так же, как версии
git push -q -f origin "refs/tags/%VERSION%" || goto :fail
if defined UPDATE_RELEASE (
  echo Релиз %VERSION% обновляется: GitHub пересоберёт APK и заменит его и описание через 10-30 минут.
) else (
  echo Релиз %VERSION% запущен: GitHub соберёт APK и выложит его с описанием через 10-30 минут.
)
echo https://github.com/Solthariel/DashchanFork/releases
goto :end

:fail
echo [ошибка] Команда git завершилась с ошибкой, смотри сообщение выше.
:end
echo.
pause
