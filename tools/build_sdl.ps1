# Build the patched SDL3.dll and install it into the SDL development package the game builds against.
param(
    [string]$generator = 'Visual Studio 18 2026',
    [string]$package = ''
)
$ErrorActionPreference = 'Stop'
$project = Split-Path -Parent $PSScriptRoot
if (-not $package)
{
    $package = Join-Path $project '.local\SDL3-3.4.18'
}
$work = Join-Path $project '.local\sdl'
$archive = Join-Path $work 'SDL-release-3.4.18.zip'
$source = Join-Path $work 'SDL-release-3.4.18'
$build = Join-Path $work 'build'
New-Item -ItemType Directory -Path $work -Force | Out-Null
if (!(Test-Path -LiteralPath $archive))
{
    Invoke-WebRequest 'https://github.com/libsdl-org/SDL/archive/refs/tags/release-3.4.18.zip' -OutFile $archive
}
if ((Get-FileHash -Algorithm SHA256 -LiteralPath $archive).Hash -ne '8A93DA90D4FB8F7797ACC626A15078BC106655DFC44102F920B5AF478222B797')
{
    throw 'Unexpected SDL source archive'
}
# Always patch a clean tree, so an older version of the patch cannot remain.
if (Test-Path -LiteralPath $source)
{
    Remove-Item -LiteralPath $source -Recurse -Force
}
Expand-Archive -LiteralPath $archive -DestinationPath $work
python (Join-Path $PSScriptRoot 'patch_sdl.py') $source
if ($LASTEXITCODE -ne 0) { throw 'SDL patch failed' }

cmake --fresh -S $source -B $build -G $generator -A x64 -DSDL_TESTS=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_SHARED=ON -DSDL_STATIC=OFF
if ($LASTEXITCODE -ne 0) { throw 'SDL configuration failed' }
cmake --build $build --config Release --parallel 12
if ($LASTEXITCODE -ne 0) { throw 'SDL build failed' }
Copy-Item -LiteralPath (Join-Path $build 'Release\SDL3.dll') -Destination (Join-Path $package 'lib\x64\SDL3.dll') -Force
"SDL3.dll SHA256 $((Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $package 'lib\x64\SDL3.dll')).Hash.ToLower())"
