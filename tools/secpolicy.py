#!/usr/bin/env python3
"""secpolicy.py dsm KIT OEMINPUT OUT FM... [--guest FM...]
secpolicy.py pkg OUT PKGXML

The 14901 kit's packages carry their security policy as plain files, \\Windows\\Packages\\PolicyFiles\\*.policy.xml (the
services' accounts, the capabilities and their SIDs, the applications' chambers). Nothing in the 15063 imaging tools
reads them there: those tools expect the policy already compiled into each package's manifests, which their SPKG
converter (ConvertDSM) does for files of type SecurityPolicy. The kit's manifests do have the policy's access control
lists, but none of its provisioning metadata, so an image has no service accounts at all: the phone's own services have
no ObjectName (the service control manager cannot start them) and AccountProvSvc finds nothing to provision.

dsm: for every policy file of the kit packages that go into the image, a package source directory under OUT/src (a DSM
that lists the policy file as SecurityPolicy, and the file) for ConvertDSM, which is to put its output under OUT/conv.
KIT is the adaptation kit, OEMINPUT the image's OEMInput.xml (its features pick the kit packages), FM... the Microsoft
feature manifests the image uses. One package per policy file: the converter refuses a rule that two files of one
package both state, and the kit's files do repeat a few.
The FMs after --guest are the kit's own, with the ARM32 guest packages (*.guest.cab) the image is built without:
the policy files of those guest packages are taken as well. They are not about ARM32 code: they define capabilities
that ARM64 applications hold and ask for (ID_CAP_INTERNET_EXPLORER_HKCU_WRITE: without it the setup experience may
not write the user's AcceptLanguage and stops at its language page). Only their policy files; what their manifests
write is not in the image and does not count as the kit's own.

pkg: the provisioning metadata out of the converted manifests as one ordinary OEM package source, PKGXML: the values
under HKLM\\SOFTWARE\\Microsoft\\SecurityManager and each service's ObjectName, ServiceSidType and
RequiredPrivileges. Only those: the converted packages
themselves cannot go into the image, they set the security of thousands of keys and directories that the kit's
packages already set (ImageApp: "owned twice or has its security set twice"). A list that several policy files add to
(REG_MULTI_SZ) becomes the union; a value a kit package already writes is left to the kit.

The converter works on one package at a time and leaves what spans packages to the image tools, which only do it
for packages that carry their policy compiled (the marker value offlineProvisioned). `pkg` therefore adds those
values itself (unions(), below), in the form the phone's SecRuntime.dll and AccountProvSvc read:
  ServiceGroups\\G   ServiceSids                  the SIDs of the group's services
                    UnionRequiredCapabilities    the capabilities its services require (SID strings)
                    UnionRequiredCapabilitySIDs  the same as SIDs
                    UnionRequiredPrivileges      the privileges those capabilities stand for
  ServiceAccounts\\A UnionRequiredCapabilities    the capabilities of the services that run as A (SIDs)
  Services\\S        RequiredCapabilities, RequiredPrivileges
The binary lists are "appearance counted": a count, then per item how many times it is required and the item.
Without ServiceSids a service group has no chamber (GetChamberSidFromId fails: sihost.exe stops at once); without
the unions the service accounts get no capability groups.

The same holds for the security descriptors the policy keeps in registry values (who may start or call a COM server,
open a service, ...; in the converted manifests <opaqueObject>). A policy file either states such a descriptor in
full (with an owner) or, as a capability rule, only the entries that the holders of a capability get on top of it;
the full one is often not in the policy at all but a plain value of a kit package. The kit's packages carry none of
the capability entries, so nothing that gets its access through a capability has it (dwm.exe may not start the
notification service's COM server and stops). `pkg` writes the descriptor with all entries (descriptors(), below).
The applications run at low integrity, and COM turns such callers away unless the descriptor's label admits them
((ML;;NX;;;LW), as the descriptors the kit states in full have it): a COM capability rule (flags 0x40000) adds it.
"""
import collections
import glob
import html
import json
import os
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

NS = '{http://schemas.microsoft.com/embedded/2004/10/ImageUpdate}'
SM = 'hkey_local_machine\\software\\microsoft\\securitymanager'
SVC = 'hkey_local_machine\\system\\currentcontrolset\\services\\'
# what the policy states under a service's own key: the account it runs as, that its token carries the service's SID
# (the policy's access control lists name that SID: without ServiceSidType a service may not even read its own
# keys, PhoneSvc, telrepsvc and SirepSvc stop with access denied), and the privileges it keeps
SVCVALUES = ('ObjectName', 'ServiceSidType', 'RequiredPrivileges')


def image_cabs(kit, oeminput, fms):
    """the kit packages (cab paths) the image gets, as far as security policy goes: base packages, the selected
    features', the release type's and the prerelease ones"""
    oi = ET.parse(oeminput).getroot()
    feats = {f.text.strip().upper() for f in oi.iter(NS + 'Feature')}
    release = (oi.findtext(NS + 'ReleaseType') or '').strip().lower()
    build = (oi.findtext(NS + 'BuildType') or 'fre').strip()
    cabs = []
    for fm in fms:
        for section in ET.parse(fm).getroot():
            name = section.tag.split('}')[-1]
            for pf in section.iter(NS + 'PackageFile'):
                if name == 'BasePackages':
                    ok = True
                elif name == 'Features':
                    ok = any(f.text.strip().upper() in feats for f in pf.iter(NS + 'FeatureID'))
                elif name == 'ReleasePackages':
                    ok = pf.get('ReleaseType', '').lower() == release
                elif name == 'PrereleasePackages':
                    ok = ('PRERELEASE_' + pf.get('Type', '').upper()) in feats
                else:
                    ok = False
                if ok and pf.get('Partition', 'MainOS') == 'MainOS':
                    path = pf.get('Path').replace('$(mspackageroot)', os.path.join(kit, 'MSPackages'))
                    path = path.replace('$(cputype)', 'arm64').replace('$(buildtype)', build).replace('\\', '/')
                    cab = os.path.join(path, pf.get('Name'))
                    if cab not in cabs:
                        cabs.append(cab)
    return cabs


def entry(ftype, dev, cab, size):
    return ['    <FileEntry>', '      <FileType>%s</FileType>' % ftype, '      <DevicePath>%s</DevicePath>' % dev,
            '      <CabPath>%s</CabPath>' % cab, '      <Attributes>Archive</Attributes>',
            '      <FileSize>%d</FileSize>' % size, '      <CompressedFileSize>%d</CompressedFileSize>' % size,
            '      <StagedFileSize>%d</StagedFileSize>' % size, '    </FileEntry>']


def registry_values(manifest):
    """(key, name, type, value) of the SecurityManager values and the services' own policy values (SVCVALUES) in one
    manifest"""
    t = open(manifest, encoding='utf-8', errors='replace').read()
    if 'ecurityManager' not in t and 'ObjectName' not in t:
        return
    for km in re.finditer(r'<registryKey keyName="([^"]*)"[^>]*>(.*?)</registryKey>', t, re.S):
        key = html.unescape(km.group(1))
        # (the kit's packages write some services' values under ControlSet001: the same key)
        key = re.sub(r'(?i)^(HKEY_LOCAL_MACHINE\\SYSTEM\\)ControlSet001\\', lambda m: m.group(1) + 'CurrentControlSet' + chr(92), key)
        lk = key.lower()
        if not (lk.startswith(SM) or lk.startswith(SVC)):
            continue
        for vm in re.finditer(r'<registryValue ([^>]*?)/>', km.group(2)):
            a = dict(re.findall(r'(\w+)="([^"]*)"', vm.group(1)))
            name = html.unescape(a.get('name', ''))
            if (lk.startswith(SVC) and name not in SVCVALUES) or name == 'offlineProvisioned':
                continue                                # (offlineProvisioned: a marker for the image tools, no data)
            yield key, name, a.get('valueType', 'REG_SZ'), html.unescape(a.get('value', ''))


def dsm(kit, oeminput, out, fms):
    guestfms = []
    if '--guest' in fms:
        fms, guestfms = fms[:fms.index('--guest')], fms[fms.index('--guest') + 1:]
    device = ET.parse(oeminput).getroot().findtext(NS + 'Device').strip()
    os.makedirs(os.path.join(out, 'src'), exist_ok=True)
    os.makedirs(os.path.join(out, 'kit'), exist_ok=True)
    policies = {}                                       # policy file name -> bytes
    with tempfile.TemporaryDirectory() as t:
        cabs = image_cabs(kit, oeminput, fms)
        guest = [c for c in image_cabs(kit, oeminput, guestfms)
                 if c not in cabs and re.search(r'\.guest.*\.cab$', c, re.I) and os.path.exists(c)] if guestfms else []
        for n, cab in enumerate(cabs + guest):
            if not os.path.exists(cab):
                sys.exit('secpolicy: the feature manifests name %s, which the kit does not have' % cab)
            d = os.path.join(t, str(n))
            for pattern in ('*.policy.xml',) if cab in guest else ('*.policy.xml', '*.manifest'):
                subprocess.run(['cabextract', '-q', '-d', d, '-F', pattern, cab], check=True,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            for r, _, fs in os.walk(d):
                for f in fs:
                    if f.endswith('.manifest'):
                        # how the kit spells the services' keys (the converter gives them in capitals)
                        text = open(os.path.join(r, f), encoding='utf-8', errors='replace').read()
                        with open(os.path.join(out, 'kit', 'services.txt'), 'a') as v:
                            for name in set(re.findall(r'keyName="HKEY_LOCAL_MACHINE\\SYSTEM\\(?:CurrentControlSet|ControlSet001)\\'
                                                       r'[Ss]ervices\\([^"\\]+)"', text)):
                                v.write(name + '\n')
                        # the security descriptors the kit's packages write as plain values: `pkg` adds the
                        # policy's capability entries to them
                        with open(os.path.join(out, 'kit', 'descriptors.txt'), 'a') as v:
                            for km in re.finditer(r'<registryKey keyName="([^"]*)"[^>]*>(.*?)</registryKey>', text, re.S):
                                for vm in re.finditer(r'<registryValue ([^>]*?)/>', km.group(2)):
                                    a = dict(re.findall(r'(\w+)="([^"]*)"', vm.group(1)))
                                    d = a.get('value', '')
                                    if (a.get('valueType') == 'REG_BINARY' and len(d) >= 40 and d[:4] == '0100'
                                            and re.fullmatch('[0-9A-Fa-f]+', d) and int(d[6:8], 16) & 0x80):
                                        v.write('%s\t%s\t%s\n' % (html.unescape(km.group(1)),
                                                                  html.unescape(a.get('name', '')), d))
                        # what the kit's packages write themselves: `pkg` leaves those values alone
                        with open(os.path.join(out, 'kit', 'values.txt'), 'a') as v:
                            for key, name, _, _ in registry_values(os.path.join(r, f)):
                                v.write('%s\t%s\n' % (key.lower(), name.lower()))
                    elif os.path.basename(r).lower() == 'policyfiles':   # (CustomizationPolicy has other *.policy.xml)
                        data = open(os.path.join(r, f), 'rb').read()
                        if policies.setdefault(f, data) != data:
                            sys.exit('secpolicy: two kit packages carry a different %s' % f)
    open(os.path.join(out, 'kit', 'values.txt'), 'a').close()
    open(os.path.join(out, 'kit', 'services.txt'), 'a').close()
    for f in sorted(policies, key=str.lower):
        sub = 'Woa64SecPolicy.' + f[:-len('.policy.xml')]
        d = os.path.join(out, 'src', sub)
        os.makedirs(d, exist_ok=True)
        open(os.path.join(d, '2_policy.xml'), 'wb').write(policies[f])
        x = ['<?xml version="1.0" encoding="UTF-8"?>',
             '<Package xmlns="http://schemas.microsoft.com/embedded/2004/10/ImageUpdate">', '  <Identity>',
             '    <Owner>AkiWP</Owner>', '    <Component>%s</Component>' % device,
             '    <SubComponent>%s</SubComponent>' % sub, '    <Version Major="10" Minor="0" QFE="14901" Build="0" />',
             '  </Identity>', '  <ReleaseType>Production</ReleaseType>', '  <OwnerType>OEM</OwnerType>',
             '  <BuildType>Retail</BuildType>', '  <CpuType>ARM64</CpuType>', '  <Platform>%s</Platform>' % device,
             '  <Partition>MainOS</Partition>', '  <IsRemoval>false</IsRemoval>',
             '  <IsBinaryPartition>false</IsBinaryPartition>', '  <Files>']
        x += entry('Manifest', '\\Windows\\Packages\\DsmFiles\\AkiWP.%s.%s.dsm.xml' % (device, sub), 'man.dsm.xml', 0)
        x += entry('SecurityPolicy', '\\Windows\\Packages\\PolicyFiles\\AkiWP.%s.%s.policy.xml' % (device, sub),
                   '2_policy.xml', len(policies[f]))
        x += ['  </Files>', '</Package>', '']
        open(os.path.join(d, 'man.dsm.xml'), 'w', newline='\r\n').write('\n'.join(x))
    open(os.path.join(out, 'device.txt'), 'w').write(device)
    print('secpolicy: %d policy files' % len(policies))


def sid_string(hexsid):
    b = bytes.fromhex(hexsid)
    auth = int.from_bytes(b[2:8], 'big')
    subs = [int.from_bytes(b[8 + 4 * i:12 + 4 * i], 'little') for i in range(b[1])]
    return 'S-%d-%d%s' % (b[0], auth, ''.join('-%d' % x for x in subs))


def counted(items):
    """an appearance counted list (REG_BINARY, as hex): items is an ordered {item hex: appearances}"""
    out = len(items).to_bytes(4, 'little').hex()
    for item, n in items.items():
        out += n.to_bytes(4, 'little').hex() + item
    return out.upper()


def uncounted(hexlist, size=None):
    """the items of an appearance counted list: [(item hex, appearances)]; SIDs unless size (bytes) is given"""
    b = bytes.fromhex(hexlist)
    out, at = [], 4
    for _ in range(int.from_bytes(b[:4], 'little')):
        n = int.from_bytes(b[at:at + 4], 'little')
        length = size or 8 + 4 * b[at + 5]
        out.append((b[at + 4:at + 4 + length].hex().upper(), n))
        at += 4 + length
    return out


def unions(vals):
    """the values that span policy files (see the top of this file), added to vals"""
    def sub(kind):                                      # {NAME: {value name lower: value}} of SecurityManager\kind
        out = collections.OrderedDict()
        prefix = SM + '\\' + kind.lower() + '\\'
        for (key, name), v in vals.items():
            if key.startswith(prefix) and '\\' not in key[len(prefix):]:
                out.setdefault(v[0][len(prefix):], {})[name] = v[3]
        return out

    def put(kind, node, name, vtype, value):
        key = 'HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\SecurityManager\\%s\\%s' % (kind, node)
        vals[(key.lower(), name.lower())] = [key, name, vtype, value]

    services, groups, accounts, caps = sub('Services'), sub('ServiceGroups'), sub('ServiceAccounts'), sub('Capabilities')
    upper = {n.upper(): n for n in services}
    requires = collections.OrderedDict((n, []) for n in services)       # service -> its capabilities, in order
    for cap, v in caps.items():
        if 'servicecapabilitysid' not in v:
            continue
        for element in v.get('boundcapabilityrequiringelements', []):
            if element.upper() in upper:
                requires[upper[element.upper()]].append(cap)

    def collect(members):
        sids, privs = collections.OrderedDict(), collections.OrderedDict()
        for svc in members:
            for cap in requires[svc]:
                sid = caps[cap]['servicecapabilitysid'].upper()
                sids[sid] = sids.get(sid, 0) + 1
                for luid, _ in uncounted(caps[cap].get('privileges', '00000000'), 8):
                    privs[luid] = privs.get(luid, 0) + 1
        return sids, privs

    odd = 0
    for group in groups:
        members = [n for n, v in services.items() if v.get('servicegroup', '').upper() == group.upper()]
        sids, privs = collect(members)
        put('ServiceGroups', group, 'ServiceSids', 'REG_BINARY',
            counted(collections.OrderedDict((services[n]['servicesid'].upper(), 1) for n in members)))
        if sids:
            put('ServiceGroups', group, 'UnionRequiredCapabilities', 'REG_MULTI_SZ', [sid_string(x) for x in sids])
        put('ServiceGroups', group, 'UnionRequiredCapabilitySIDs', 'REG_BINARY', counted(sids))
        put('ServiceGroups', group, 'UnionRequiredPrivileges', 'REG_BINARY', counted(privs))
        bound = {c for c, v in caps.items() if group.upper() in [g.upper() for g in v.get('boundservicegroups', [])]
                 and 'servicecapabilitysid' in v}
        odd += len(bound ^ {c for n in members for c in requires[n]})
    for account in accounts:
        members = [n for n, v in services.items()
                   if (v.get('serviceaccount') or groups.get(v.get('servicegroup', ''), {}).get('serviceaccount')
                       or next((g.get('serviceaccount', '') for gn, g in groups.items()
                                if gn.upper() == v.get('servicegroup', '').upper()), '')).upper() == account.upper()]
        if members:
            put('ServiceAccounts', account, 'UnionRequiredCapabilities', 'REG_BINARY', counted(collect(members)[0]))
    for svc in services:
        sids, privs = collect([svc])
        if sids:
            put('Services', svc, 'RequiredCapabilities', 'REG_MULTI_SZ', [sid_string(x) for x in sids])
        put('Services', svc, 'RequiredPrivileges', 'REG_BINARY', counted(privs))
    print('secpolicy: unions for %d service groups, %d accounts, %d services (%d capability bindings differ from '
          'the converter\'s BoundServiceGroups)' % (len(groups), len(accounts), len(services), odd))


HKLM = 'hkey_local_machine' + chr(92)
# what applies where neither the policy nor a kit package states the descriptor in full
DEFAULT_SD = {
    'launchpermission': 'O:BAG:BAD:(A;;CCDCLCSWRP;;;BA)(A;;CCDCLCSWRP;;;IU)(A;;CCDCLCSWRP;;;SY)',   # Ole's default
    'accesspermission': 'O:BAG:BAD:(A;;CCDC;;;PS)(A;;CCDC;;;SY)(A;;CCDC;;;BA)',
    # a service without a Security value (the service control manager's default)
    'security': 'O:SYG:SYD:(A;;CCLCSWRPWPDTLOCRRC;;;SY)(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)(A;;CCLCSWLOCRRC;;;IU)'
                '(A;;CCLCSWLOCRRC;;;SU)',
}


def descriptors(out, spelled):
    """the registry values that hold a security descriptor some capability rule adds entries to:
    [(key, name, hex)] with all entries, key as the package source spells it"""
    kit = {}                                            # (key, name) lower -> (key, name, hex) of the kit's packages
    path = os.path.join(out, 'kit', 'descriptors.txt')
    for line in open(path) if os.path.exists(path) else []:
        key, name, data = line.rstrip('\n').split('\t')
        key = re.sub('(?i)currentcontrolset', 'ControlSet001', key, count=1)
        kit[(key.lower(), name.lower())] = (key, name, data)
    rules = collections.OrderedDict()                   # (key, name) lower -> [key, name, full rules, added entries,
                                                        #                       admits low integrity callers]
    for m in sorted(glob.glob(os.path.join(out, 'conv', '**', '*.manifest'), recursive=True)):
        t = open(m, encoding='utf-8', errors='replace').read()
        if '<opaqueObject' not in t:
            continue
        for km in re.finditer(r'<registryKey keyName="([^"]*)"[^>]*>(.*?)</registryKey>', t, re.S):
            key = re.sub('(?i)currentcontrolset', 'ControlSet001', html.unescape(km.group(1)), count=1)
            for om in re.finditer(r'<opaqueObject ([^>]*?)/?>', km.group(2)):
                a = {k: html.unescape(v) for k, v in re.findall(r'(\w+)="([^"]*)"', om.group(1))
                     if v != '(empty)'}                 # (an ACL without entries)
                k = (key.lower(), a['name'].lower())
                r = rules.setdefault(k, [key, a['name'], [], [], False])
                if 'owner' in a:
                    r[2].append(a['owner'] + 'D:' + a.get('dacl', '') + ('S:' + a['sacl'] if 'sacl' in a else ''))
                elif a.get('dacl'):
                    r[3].append(a['dacl'])
                    r[4] = r[4] or bool(int(a.get('flags', '0')) & 0x40000)
    jobs, names, nobase, absent = [], [], 0, 0
    for k, (key, name, full, added, low_callers) in rules.items():
        if not added:
            continue                                    # stated in full only: the kit's packages have those
        low = k[0]
        svc = re.match(re.escape(HKLM) + r'system\\controlset001\\services\\([^\\]+)(.*)', low)
        if svc and svc.group(1) not in spelled:
            absent += 1
            continue                                    # the policy names a service the image does not have
        if full:
            base = {'sddl': full[0]}
        elif k in kit:
            base = {'hex': kit[k][2]}
        elif (low.startswith(HKLM + 'software\\classes\\appid\\') and name.lower() in DEFAULT_SD) or \
                (svc and svc.group(2) == '\\security' and name.lower() == 'security'):
            base = {'sddl': DEFAULT_SD[name.lower()]}
        else:
            nobase += 1                                 # (trace sessions, ...: nothing to add the entries to)
            continue
        if k in kit:
            key, name = kit[k][:2]                      # one value, one spelling
        if svc:
            where = '$(hklm.currentcontrolset)\\Services\\' + spelled[svc.group(1)] + key[len(key) - len(svc.group(2)):]
        elif low.startswith(HKLM + 'system\\controlset001\\'):
            where = '$(hklm.currentcontrolset)' + key[len(HKLM + 'system\\controlset001'):]
        elif low.startswith(HKLM + 'software\\'):
            where = '$(hklm.software)' + key[len(HKLM + 'software'):]
        else:
            sys.exit('secpolicy: a security descriptor under %s' % key)
        jobs.append(dict(base, add=added, label=low_callers))
        names.append((where, name))
    with tempfile.TemporaryDirectory() as t:
        json.dump(jobs, open(os.path.join(t, 'jobs.json'), 'w'))
        ps = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'secpolicy-sd.ps1')

        def win(x):
            return subprocess.run(['wslpath', '-w', x], check=True, capture_output=True, text=True).stdout.strip()
        r = subprocess.run(['powershell.exe', '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', win(ps),
                            win(os.path.join(t, 'jobs.json'))], capture_output=True, text=True)
        got = r.stdout.split()
        if r.returncode or len(got) != len(jobs):
            sys.exit('secpolicy: merging the security descriptors failed:\n%s%s' % (r.stdout[-2000:], r.stderr[-2000:]))
    print('secpolicy: %d security descriptors with their capability entries (%d more have nothing to add to, %d are '
          'of services the image does not have)' % (len(jobs), nobase, absent))
    return [(where, name, data) for (where, name), data in zip(names, got)]


def multi(value):
    """a manifest's REG_MULTI_SZ value ("a","b") as a list"""
    return re.findall(r'"([^"]*)"', value)


def pkg(out, pkgxml):
    device = open(os.path.join(out, 'device.txt')).read().strip()
    kit = {tuple(l.rstrip('\n').split('\t')) for l in open(os.path.join(out, 'kit', 'values.txt'))}
    spelled = {l.strip().lower(): l.strip() for l in open(os.path.join(out, 'kit', 'services.txt')) if l.strip()}
    vals = collections.OrderedDict()                    # (key, name) lower -> [key, name, type, value or list]
    skipped = 0
    for m in sorted(glob.glob(os.path.join(out, 'conv', '**', '*.manifest'), recursive=True)):
        for key, name, vtype, value in registry_values(m):
            k = (key.lower(), name.lower())
            if k in kit:
                skipped += 1
                continue
            if vtype == 'REG_MULTI_SZ':
                have = vals.setdefault(k, [key, name, vtype, []])
                have[3] += [s for s in multi(value) if s not in have[3]]
            elif k not in vals:
                vals[k] = [key, name, vtype, value]
            elif vals[k][2:] != [vtype, value] and name == 'SecurityDescriptor' and vtype == 'REG_BINARY':
                # two policy files grant access to one transient object: the converter leaves the merge to the image
                # tools; the descriptor with more entries is kept (in the kit's policy it holds the other's)
                print('secpolicy: %s has two security descriptors, keeping the longer' % key)
                if len(value) > len(vals[k][3]):
                    vals[k][3] = value
            elif vals[k][2:] != [vtype, value]:
                sys.exit('secpolicy: two policy files give %s\\%s different data (%s / %s)'
                         % (key, name, vals[k][3][:60], value[:60]))
    if not vals:
        sys.exit('secpolicy: no converted manifests under %s' % os.path.join(out, 'conv'))
    unions(vals)
    bykey = collections.OrderedDict()
    for key, name, vtype, value in vals.values():
        bykey.setdefault(key.lower(), [key, []])[1].append((name, vtype, value))

    def esc(s):
        return html.escape(s, quote=True)
    x = ['<?xml version="1.0" encoding="utf-8"?>',
         '<!-- Woa64SecPolicy: the provisioning metadata of the kit\'s security policy (service and application',
         '     accounts, services, capabilities) and the services\' logon accounts. Generated by tools/secpolicy.py from',
         '     the kit\'s \\Windows\\Packages\\PolicyFiles through the 15063 SPKG converter; that file says why. -->',
         '<Package xmlns="urn:Microsoft.WindowsPhone/PackageSchema.v8.00" Owner="AkiWP" OwnerType="OEM" '
         'ReleaseType="Production" Platform="%s" Component="%s" SubComponent="Woa64SecPolicy">' % (device, device),
         '  <Components>', '    <OSComponent>', '      <RegKeys>']
    for key, values in bykey.values():
        low = key.lower()
        if low.startswith(SVC):
            if key[len(SVC):].lower() not in spelled:
                continue                                # the policy names a service the image does not have
            name = '$(hklm.currentcontrolset)\\Services\\' + spelled[key[len(SVC):].lower()]
        else:
            name = '$(hklm.software)' + key[len('hkey_local_machine\\software'):]
        x.append('        <RegKey KeyName="%s">' % esc(name))
        for vname, vtype, value in values:
            if vtype == 'REG_MULTI_SZ':
                if any(';' in s for s in value):
                    sys.exit('secpolicy: %s\\%s has a ; in a string' % (key, vname))
                value = ';'.join(value)
            elif vtype == 'REG_DWORD':
                value = '%08X' % int(value, 16)
            elif vtype == 'REG_BINARY':
                value = ','.join(value[i:i + 2] for i in range(0, len(value), 2))
            x.append('          <RegValue Name="%s" Value="%s" Type="%s"/>' % (esc(vname), esc(value), vtype))
        x.append('        </RegKey>')
    sds = collections.OrderedDict()
    for where, vname, data in descriptors(out, spelled):
        sds.setdefault(where, []).append((vname, data))
    for where, values in sds.items():
        x.append('        <RegKey KeyName="%s">' % esc(where))
        for vname, data in values:
            x.append('          <RegValue Name="%s" Value="%s" Type="REG_BINARY"/>'
                     % (esc(vname), ','.join(data[i:i + 2] for i in range(0, len(data), 2))))
        x.append('        </RegKey>')
    x += ['      </RegKeys>', '    </OSComponent>', '  </Components>', '</Package>', '']
    open(pkgxml, 'w', newline='\r\n').write('\n'.join(x))
    print('secpolicy: %d values in %d keys (%d more are the kit\'s own)' % (len(vals), len(bykey), skipped))


if __name__ == '__main__':
    if len(sys.argv) >= 6 and sys.argv[1] == 'dsm':
        dsm(sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5:])
    elif len(sys.argv) == 4 and sys.argv[1] == 'pkg':
        pkg(sys.argv[2], sys.argv[3])
    else:
        sys.exit(__doc__)
