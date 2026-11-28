# Windows-only native test launcher, separate from the Bash build/deploy tools.
# It compiles the real SPI driver with fake Arduino/ESP-IDF headers using MSVC.
# No board is contacted and no firmware is flashed by this script.
$ErrorActionPreference = 'Stop'
# Resolve source paths from this file rather than the caller's working directory.
$projectRoot = Split-Path $PSScriptRoot -Parent
Set-Location $projectRoot
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
# Ask Visual Studio's own locator for an installation containing the C++ tools;
# do not hard-code a Community/Professional edition or a specific version path.
$vsPath = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { throw 'Install Visual Studio C++ build tools to run the native SPI tests.' }
$vcvars = Join-Path $vsPath 'VC/Auxiliary/Build/vcvars64.bat'
# Keep generated commands, object files, and the test executable in a Git-ignored
# directory. The batch file preserves command quoting for paths with spaces.
New-Item -ItemType Directory -Force 'test/.build' | Out-Null
$commands = @(
  '@echo off'
  ('call "{0}" >nul' -f $vcvars)
  # vcvars sets the compiler/linker/SDK environment for THIS child process.
  'if errorlevel 1 exit /b 1'
  'cl /nologo /EHsc /std:c++17 /W4 /D_CRT_SECURE_NO_WARNINGS /Itest/host /Iinclude src/SpiLink.cpp test/host/spi_link_test.cpp /Fotest/.build/ /Fetest/.build/spi-tests.exe'
  # Include order chooses the fake SDK headers first. Compile production code
  # and the peer/assertion harness into one executable; stop if compilation fails.
  'if errorlevel 1 exit /b 1'
  'test\.build\spi-tests.exe'
)
$commands | Set-Content -LiteralPath 'test/.build/run.cmd' -Encoding ascii
# Run the batch under cmd so its call to vcvars and later cl share environment.
# Check the native exit code explicitly: ErrorActionPreference alone does not
# turn a failing external executable into a terminating PowerShell exception.
& cmd.exe /d /c test\.build\run.cmd
if ($LASTEXITCODE -ne 0) { throw 'Native SPI tests failed.' }
