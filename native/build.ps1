# Builds FollowerAutoEquip.dll (Release, SE + AE) in native/build/release. Needs VS 2022 Build Tools, CMake, Ninja and
# vcpkg (VCPKG_ROOT), the same setup as FollowerNameplates.
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$vs = Get-ChildItem "C:\Program Files*\Microsoft Visual Studio\2022\*\Common7\Tools\Launch-VsDevShell.ps1" | Select-Object -First 1
if (-not $vs) { throw "Visual Studio 2022 (Launch-VsDevShell.ps1) not found" }
& $vs.FullName -Arch amd64 -HostArch amd64 -SkipAutomaticLocation | Out-Null
Set-Location $here
cmake --preset release
if ($LASTEXITCODE -ne 0) { throw "configure failed" }
cmake --build --preset release
if ($LASTEXITCODE -ne 0) { throw "build failed" }
Get-Item (Join-Path $here "build\release\FollowerAutoEquip.dll")
