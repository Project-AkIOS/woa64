param([Parameter(Mandatory)][string]$Bcd, [string]$Log = "$env:TEMP\akiwp-bcdedit.log")
# Edits a copy of a Windows Phone BCD store (run elevated) for bring-up: kernel/boot debugging off for the Windows
# Loader entry, test signing and no integrity checks on (development-signed 14901 binaries), boot-failure counting
# ignored (bootstatuspolicy IgnoreAllFailures: the 14822 image's stored failure count otherwise makes winload stop with
# "failed to boot multiple times in a row") and no recovery sequence. Logs bcdedit's output to $Log.
$loader = '{7619dcc9-fafe-11d9-b411-000476eba25f}'
$out = @()
foreach ($a in @(
    @('/set', $loader, 'debug', 'off'),
    @('/set', $loader, 'bootdebug', 'off'),
    @('/set', $loader, 'testsigning', 'on'),
    @('/set', $loader, 'nointegritychecks', 'on'),
    @('/set', $loader, 'bootstatuspolicy', 'IgnoreAllFailures'),
    @('/set', $loader, 'recoveryenabled', 'No'),
    @('/enum', $loader, '/v'))) {
  $out += "> bcdedit /store $Bcd $($a -join ' ')"
  $out += (& bcdedit.exe /store $Bcd @a 2>&1 | Out-String)
}
$out | Out-File -Encoding utf8 $Log
