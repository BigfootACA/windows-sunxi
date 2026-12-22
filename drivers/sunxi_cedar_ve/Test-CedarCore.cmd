@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Run from a writable build directory using an MSVC x64 developer prompt.
setlocal
set "CEDAR_SOURCE=%~dp0"
cl /nologo /std:c17 /W4 /WX /TC /O2 "%CEDAR_SOURCE%cedar_validation.c" "%CEDAR_SOURCE%test_cedar_validation.c" /Fe:cedar-validation-host.exe || exit /b 1
cedar-validation-host.exe || exit /b 1
cl /nologo /std:c17 /W4 /WX /TC /O2 "%CEDAR_SOURCE%cedar_validation.c" "%CEDAR_SOURCE%cedar_core.c" "%CEDAR_SOURCE%test_cedar_core.c" /Fe:cedar-core-host.exe || exit /b 1
cedar-core-host.exe || exit /b 1
