@echo off
rem MESHtop: make a map pack for your area. It asks where (a city, zip code or "lat, lon") and how many miles.
cd /d "%~dp0"
where node >nul 2>nul
if errorlevel 1 (
  echo Node.js is not installed. Get the LTS version from https://nodejs.org, then run this again.
  pause
  exit /b 1
)
if not exist "node_modules\@maplibre\maplibre-gl-native" (
  echo Installing what the map maker needs, once...
  call npm install --no-audit --no-fund
  if errorlevel 1 (
    pause
    exit /b 1
  )
)
node make-map-pack.mjs --ask %*
echo.
pause
