# Asks the player's Steam client whether this account owns an app, with the same three Steam.dll calls hitman2.exe makes
# before it starts. Steam.dll is 32-bit, so this must run in the 32-bit PowerShell. It only asks; it changes nothing.
# Prints "<SteamStartup result> <SteamIsAppSubscribed result> <subscribed>".
param([Parameter(Mandatory)][string]$steam, [Parameter(Mandatory)][uint32]$app)
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class steam_api
{
    [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool SetDllDirectory(string path);
    [DllImport("Steam.dll", CallingConvention = CallingConvention.Cdecl)]
    public static extern int SteamStartup(uint mask, byte[] error);
    [DllImport("Steam.dll", CallingConvention = CallingConvention.Cdecl)]
    public static extern int SteamIsAppSubscribed(uint app, out int subscribed, out int reserved, byte[] error);
    [DllImport("Steam.dll", CallingConvention = CallingConvention.Cdecl)]
    public static extern int SteamCleanup(byte[] error);
}
'@

[void][steam_api]::SetDllDirectory($steam)
$error_block = New-Object byte[] 1024
$subscribed = 0
$reserved = 0
$checked = 0
$started = [steam_api]::SteamStartup(0xe, $error_block)
if ($started)
{
    $checked = [steam_api]::SteamIsAppSubscribed($app, [ref]$subscribed, [ref]$reserved, $error_block)
    [void][steam_api]::SteamCleanup((New-Object byte[] 1024))
}
Write-Output "$started $checked $subscribed"
