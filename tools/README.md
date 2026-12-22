# ARM64 driver builds

Use an x64 Windows host with Visual Studio, the ARM64 MSVC tools, and WDK
integration. The build script and smoke project default to SDK/WDK
10.0.28000.0. For an EWDK
installation, run the commands from PowerShell launched in its build
environment. The build script uses MSBuild from PATH or finds x64 MSBuild
through Visual Studio's `vswhere`.

```powershell
.\tools\build.ps1
.\tools\build.ps1 -Configuration Release -CodeAnalysis
.\tools\build.ps1 -Project .\tests\sunxi_kmdf_smoke\sunxi_kmdf_smoke.vcxproj
```

Use `-WdkVersion` to select a different installed kit. Outputs and symbols
are under `out/bin/ARM64/<Configuration>/<ProjectName>/` and intermediates
are under `out/obj/ARM64/<Configuration>/<ProjectName>/`.

Use the smoke `.vcxproj` as the KMDF project template. Give each project a
distinct GUID, add it to both ARM64 configurations in the solution, and
import `props/sunxi.props` after `Microsoft.Cpp.props` using a relative path.
Set `SunxiEnableWpp` before that import for WPP projects. A project using
TraceLogging can include its provider in source and omit the WPP setting.
Set `DriverType` and any library dependencies for the framework the driver uses.

## Stage a development package

```powershell
$package = .\tools\stage.ps1
$package.FullName
.\tools\stage.ps1 -ProjectName sunxi_kmdf_smoke -Configuration Release
```

The staging script copies the WDK package into a fresh directory under
`out/stage/ARM64/<Configuration>/<ProjectName>/`. By default it test-signs
the SYS files, runs Inf2Cat for Windows 11 24H2 ARM64, signs and verifies the
catalog signatures, and exports the public signing certificate. Generated
private keys are temporary in the current user's Personal certificate
store. Use `-CertificateThumbprint` to reuse a development certificate
whose private key is already in that store.

Use `-PackageDir` to stage a WDK package from another directory or
`-Unsigned` to stage without signing. You can also run
`test-sign.ps1 -PackageDir <fresh-unsigned-package>` independently.
Pass `-WdkVersion` or `-WdkBin` to staging/signing when using an alternate
kit. The WDK bin directory contains the `x64` and `x86` tool directories.

The smoke driver matches the synthetic hardware ID `Root\SunxiKmdfSmoke`.
Staging prepares files for a separate deployment step. A load test requires
a test-enabled ARM64 target that trusts the test certificate and has a
root-enumerated device instance with that hardware ID.
