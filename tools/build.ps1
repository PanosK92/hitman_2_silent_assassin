# Builds Hitman 2: Silent Assassin into ../binaries. The first run needs the game installed through Steam.
param([string]$configuration = 'Release')
$ErrorActionPreference = 'Stop'
$source = Split-Path $PSScriptRoot
# The translator needs a Python with capstone, prepare.py one with unicorn as well.
$python = $null
foreach ($version in '3.14', '3.13', '3.12', '3.11')
{
    $candidate = & py "-$version" -c "import capstone, unicorn, sys; print(sys.executable)" 2>$null
    if ($LASTEXITCODE -eq 0)
    {
        $python = $candidate
        break
    }
}
if (-not $python)
{
    throw 'No Python with the capstone and unicorn packages was found'
}
if (-not (Test-Path "$source\original\hitman2_unpacked.exe") -or -not (Test-Path "$source\original\hitman2_imports.txt"))
{
    & $python -B "$source\tools\prepare.py"
    if ($LASTEXITCODE)
    {
        exit $LASTEXITCODE
    }
}
# The game prepares the player's own install on first launch.
$build = "$source\.local\build"
cmake -S $source -B $build -G 'Visual Studio 18 2026' -A x64 "-DPython3_EXECUTABLE=$python"
if ($LASTEXITCODE)
{
    exit $LASTEXITCODE
}
cmake --build $build --config $configuration -- /m /v:minimal /nologo
exit $LASTEXITCODE
