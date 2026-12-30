# Refresh standalone checkout snapshots from the shared development sources.
$ErrorActionPreference = 'Stop'
$source = Split-Path -Parent $PSScriptRoot
$root = (Resolve-Path -LiteralPath "$source/../../..").Path
$files = @('launcher/CMakeLists.txt', 'launcher/src/launcher.cpp', 'launcher/src/launcher_linux.cpp',
           'tools/x86/cpu.h', 'tools/x86/cpu.cpp', 'tools/x86/pentium3_estimates.h', 'tools/x86/x86_ops.h',
           'tools/x86/translate.py', 'tools/x86/win32/imports.h', 'tools/x86/win32/imports.cpp',
           'tools/x86/win32/memory.h', 'tools/x86/win32/memory.cpp')
$files += Get-ChildItem -LiteralPath "$root/launcher/include" -Recurse -File |
    Where-Object { $_.Extension -in '.h', '.inl' } |
    ForEach-Object { $_.FullName.Substring($root.Length + 1) }
foreach ($name in $files) {
    $target = Join-Path $source $name
    New-Item -ItemType Directory -Path (Split-Path -Parent $target) -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $root $name) -Destination $target
}
