"""One kit cab in the build's package root (msroot) with a member restored to the content its manifest states.

usage: k15254-restore.py MSROOT_CAB MEMBER_SUFFIX
The 15254 kit was put together from an image that had booted: \\windows\\System32\\CHARGELOG.txt in
Microsoft.RELEASE_TEST.MSN.EFIESP.cab holds a phone's charge log, not the 102400 bytes of CR LF the package's manifest
has the hash of. The kit itself stays as it is; msroot's hard link is replaced by a repacked cab.
"""
import hashlib, os, shutil, subprocess, sys, tempfile

cab, suffix = sys.argv[1], sys.argv[2].lower()
PRISTINE = b'\r\n' * 51200
assert hashlib.sha256(PRISTINE).hexdigest() == '9c0d20b9999f480ecb52021df67e956dcf26121934e938784932694451c82573'
work = tempfile.mkdtemp(dir='/mnt/c/akios-woa64', prefix='restore.')
x = os.path.join(work, 'x')
names = [l.split('|', 2)[2].strip() for l in subprocess.run(['cabextract', '-l', cab], capture_output=True, text=True).stdout.splitlines()
         if l.count('|') == 2 and not l.startswith(' File size')]
subprocess.run(['cabextract', '-q', '-d', x, cab], check=True)
hit = [n for n in names if n.lower().endswith(suffix)]
assert len(hit) == 1, hit
if open(os.path.join(x, hit[0]), 'rb').read() == PRISTINE:
    sys.exit('already restored')
open(os.path.join(x, hit[0]), 'wb').write(PRISTINE)
win = lambda p: subprocess.run(['wslpath', '-w', p], capture_output=True, text=True).stdout.strip()
ddf = ['.OPTION EXPLICIT', '.Set CabinetNameTemplate=out.cab', '.Set DiskDirectoryTemplate=%s' % win(work),
       '.Set Cabinet=on', '.Set Compress=on', '.Set CompressionType=LZX', '.Set MaxDiskSize=0', '.Set CabinetFileCountThreshold=0',
       '.Set FolderFileCountThreshold=0', '.Set FolderSizeThreshold=0', '.Set MaxCabinetSize=0', '.Set UniqueFiles=off',
       '.Set RptFileName=nul', '.Set InfFileName=nul']
for n in names:
    ddf.append('"%s" "%s"' % (win(os.path.join(x, n)), n.replace('/', '\\')))
open(os.path.join(work, 'r.ddf'), 'w', newline='\r\n').write('\n'.join(ddf) + '\n')
subprocess.run(['makecab.exe', '/F', win(os.path.join(work, 'r.ddf'))], check=True, stdout=subprocess.DEVNULL, cwd=work)
out = os.path.join(work, 'out.cab')
got = [l.split('|', 2)[2].strip() for l in subprocess.run(['cabextract', '-l', out], capture_output=True, text=True).stdout.splitlines()
       if l.count('|') == 2 and not l.startswith(' File size')]
assert got == names, (len(got), len(names))
os.remove(cab)                       # unlink: never write through the hard link to the kit
shutil.move(out, cab)
shutil.rmtree(work)
print('restored %s in %s' % (hit[0].split('/', 1)[1], cab))
