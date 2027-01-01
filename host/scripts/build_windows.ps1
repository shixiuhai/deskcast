# Build the single-file Windows executable: dist\deskcast-host.exe
# Run from host\ with the same Python dependencies installed.
Set-Location (Split-Path -Parent $PSScriptRoot)
python -m PyInstaller --noconfirm --clean --onefile `
  --name deskcast-host `
  --icon "assets\deskcast.ico" `
  --add-data "deskcast_host/web;deskcast_host/web" `
  --add-data "assets;assets" `
  deskcast_main.py
Write-Host "Built: $(Get-Location)\dist\deskcast-host.exe"
