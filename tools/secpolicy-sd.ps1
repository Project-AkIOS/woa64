# secpolicy-sd.ps1 JOBS.json
# For secpolicy.py: each job is a security descriptor (sddl, or hex: self-relative binary) and lists of entries
# (SDDL ACE strings) to add to its DACL, and whether it is to admit low integrity callers (label: a mandatory
# label, unless it has one); prints the resulting descriptors as hex, one per line.
param([string]$Jobs)
$ErrorActionPreference = 'Stop'
foreach ($job in (Get-Content -Raw $Jobs | ConvertFrom-Json)) {
    if ($job.hex) {
        $bytes = [byte[]]::new($job.hex.Length / 2)
        for ($i = 0; $i -lt $bytes.Length; $i++) { $bytes[$i] = [Convert]::ToByte($job.hex.Substring(2 * $i, 2), 16) }
        $sd = [System.Security.AccessControl.RawSecurityDescriptor]::new($bytes, 0)
    } else {
        try { $sd = [System.Security.AccessControl.RawSecurityDescriptor]::new([string]$job.sddl) }
        catch { throw ('not SDDL: ' + $job.sddl) }
    }
    if ($null -eq $sd.DiscretionaryAcl) {
        $sd.DiscretionaryAcl = [System.Security.AccessControl.RawAcl]::new(2, 0)
    }
    $have = @{}
    foreach ($ace in $sd.DiscretionaryAcl) {
        $b = [byte[]]::new($ace.BinaryLength); $ace.GetBinaryForm($b, 0); $have[[BitConverter]::ToString($b)] = 1
    }
    foreach ($aces in $job.add) {
        try { $more = [System.Security.AccessControl.RawSecurityDescriptor]::new('D:' + [string]$aces) }
        catch { throw ('not SDDL entries: ' + $aces) }
        foreach ($ace in $more.DiscretionaryAcl) {
            $b = [byte[]]::new($ace.BinaryLength); $ace.GetBinaryForm($b, 0)
            $k = [BitConverter]::ToString($b)
            if (-not $have.ContainsKey($k)) {
                $have[$k] = 1
                $sd.DiscretionaryAcl.InsertAce($sd.DiscretionaryAcl.Count, $ace)
            }
        }
    }
    if ($job.label -and ($null -eq $sd.SystemAcl)) {
        $sd.SystemAcl = [System.Security.AccessControl.RawSecurityDescriptor]::new('S:(ML;;NX;;;LW)').SystemAcl
        $sd.SetFlags($sd.ControlFlags -bor [System.Security.AccessControl.ControlFlags]::SystemAclPresent)
    }
    $out = [byte[]]::new($sd.BinaryLength); $sd.GetBinaryForm($out, 0)
    [BitConverter]::ToString($out).Replace('-', '')
}
