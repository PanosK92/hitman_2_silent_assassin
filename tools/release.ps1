# Stage the same Windows release in Actions and in an isolated local rehearsal.
param(
    [Parameter(Mandatory)][ValidatePattern('^\d+\.\d+$')][string]$Version,
    [string]$Python = (Get-Command python).Source
)
$ErrorActionPreference = 'Stop'
$source = Split-Path -Parent $PSScriptRoot
$build = Join-Path $source '.local/build-ci'
$compiler = Join-Path $source '.local/dxc/bin/x64/dxc.exe'
if (!(Test-Path -LiteralPath $compiler)) { throw "Missing SPIR-V compiler in $compiler" }
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$installation = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationVersion
$generator = switch ($installation.Split('.')[0]) {
    '18' { 'Visual Studio 18 2026' }
    '17' { 'Visual Studio 17 2022' }
    default { throw "Unsupported Visual Studio version: $installation" }
}
$options = @(
    "-DPython3_EXECUTABLE=$Python", "-DHM2_VERSION=$Version", "-DHM2_DXC_SPIRV=$compiler",
    "-DX86_DIR=$source/tools/x86", "-DRECOMPILATIONS_LAUNCHER_DIR=$source/launcher",
    '-DHM2_PUBLIC_ART=ON', '-DHM2_PUBLISH=OFF', '-DHM2_PUBLIC_SYMBOLS=ON'
)
# A hosted runner should compile at most four large translated pages at a time.
if ($env:GITHUB_ACTIONS -eq 'true') { $options += '-DHM2_COMPILER_JOBS=2' }
cmake -S $source -B $build -G $generator -A x64 @options
if ($LASTEXITCODE) { throw 'Release configuration failed' }
cmake --build $build --config Release --parallel 2
if ($LASTEXITCODE) { throw 'Release compilation failed' }

# Test outside the build and outside any user package. Only the EXE may be present.
$dist = Join-Path $source '.local/dist'
$check = Join-Path $build ('standalone-' + [guid]::NewGuid().ToString('N'))
$asset = 'hitman_2_silent_assassin_windows.exe'
New-Item -ItemType Directory -Force -Path $dist, $check | Out-Null
$exe = Join-Path $check $asset
Copy-Item -LiteralPath "$build/Release/hitman_2_silent_assassin.exe" -Destination $exe
$env:SDL_AUDIO_DRIVER = 'dummy'
$env:HM2_UNATTENDED = '1'
$result = Start-Process -FilePath $exe -WorkingDirectory $check -ArgumentList '--verify-launcher' -WindowStyle Hidden -Wait -PassThru
if ($result.ExitCode) { throw "Standalone launcher failed with exit code $($result.ExitCode)" }
$sha = (Get-FileHash -LiteralPath $exe).Hash.ToLowerInvariant()
Move-Item -LiteralPath $exe -Destination (Join-Path $dist $asset) -Force
Set-Content -LiteralPath "$dist/SHA256SUMS.txt" -Value "$sha  $asset" -Encoding ascii
if (!(Get-ChildItem -LiteralPath $check -Force)) { [IO.Directory]::Delete($check) }
Write-Output "Verified v$Version ($sha)"
