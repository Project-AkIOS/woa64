# akita

Windows drivers for the Google Pixel 8a ("akita", Google Tensor G3), for ARM64 Windows 10 Mobile (build 14901) booted
by the akitawoa64 UEFI firmware. akios builds, signs and packages them with `ak --target woa64 drivers` (see akios'
docs/woa64.md); the steps below are for building one by hand.

| Driver | Device | Hardware ID | Kind |
| --- | --- | --- | --- |
| [Woa64Display](Woa64Display) | the panel's framebuffer (the firmware's GOP, scanned out by DECON0) | `ACPI\AKWP0003` | WDDM display-only (KMDOD) |
| [Woa64Wdt](Woa64Wdt) | the two APC cluster watchdogs (CL0 0x10060000, CL1 0x10070000) | none (boot-start service) | WDM |
| [Woa64Ufs](Woa64Ufs) | UFS host controller (Samsung UFS IP) | `ACPI\AKWP0001` | Storport miniport |

## Woa64Display

A display-only driver for the framebuffer the firmware leaves the panel reading (1080 x 2400, X8R8G8B8, pitch 4320,
0xFAC00000; DSP0's `_CRS` also lists it). It takes the boot framebuffer over (`DxgkCbAcquirePostDisplayOwnership`,
which hands it the address, size and format the boot loader passed on), reports
one internal panel with one mode, and copies every present into the framebuffer. It does not program DECON0 or the
DSI host: resolution, refresh and panel power stay as the bootloader set them. Mode timings are reported as
`D3DKMDT_FREQUENCY_NOTSPECIFIED` for both the target and the monitor source mode (real numbers made dxgkrnl reject
the mode, or never commit a VidPn).

## Woa64Wdt

Keeps the bootloader's armed watchdogs fed from a 1 s timer DPC (see the header of Woa64Wdt.c). A plain boot-start
service with no INF: the OEM package installs its service key.

## Woa64Ufs

A Storport miniport for the UFS host. The inbox UFSHCI driver (storufs.sys) cannot run this host: link start-up and
power mode changes need Samsung's PHY and UniPro programming, and each request slot needs its nexus type set before
its doorbell. Woa64Ufs takes the controller over in the state the firmware leaves it in (link up in high-speed mode,
device initialised), installs its own request list, and sends SCSI commands to UFS logical units 0-7. Data buffers
are split into PRDT entries of at most 4 KiB.

Not yet supported: task management requests, query requests, power management, and re-initialising the link after a
host error. The current firmware DSDT gives UFS0 storufs' Qualcomm ID instead, so this driver is not installed.

## Partitions

Windows needs three partitions on UFS LUN 0 (`sda`, 4096-byte sectors), which `ak --target woa64 flash` writes by
name: `MainOS` (at least the FFU's MainOS, about 2 GiB), `Data` (the rest) and `EFIESP` (512 MiB, the ESP's type
GUID and attributes). On akita they take the place of AkIOS' partitions after `userdata` (`ios_system` ...
`ios_data`, and AkIOS' `esp`): **making them removes the ios target from the phone**. Entries 1-34 (Android, its
`userdata`) and the bootloader LUNs are not touched. Done once, by hand:

1. Back up: as root on the phone, read sda's first 6 and last 6 sectors (`dd ... bs=4096`) and keep the copies and a
   full list of the partitions (`/sys/block/sda/sda*/{start,size,uevent}`) off the phone.
2. `python3 ../tools/gpt-woa64.py PRIMARY.bin BACKUP_TAIL.bin OUT/`: checks the layout is the one it expects (CRCs,
   primary = backup, only `ios_*`/`esp` past `userdata`), prints the old and new tables and writes the new sectors.
   Read its output before going on.
3. Write `primary-new.bin`'s sectors 1-5 and `backup-new.bin` (the last 5 sectors) back, reboot, and check the
   partition list. A wrong GPT write can make the phone unbootable: keep the backups where fastboot or another
   machine can reach them.

`../tools/gpt-setguid.py` changes one entry's unique GUID the same way (MainOS' mount points name the Data volume by
the GUID its FFU gave it).

## Building by hand

Requirements (the versions akios is tested with):

- Visual Studio 2017 (15.9) with the "Desktop development with C++" workload and "Visual C++ compilers and libraries for ARM64"
- Windows SDK 10.0.16299.91 and WDK 10.0.16299.15 (with the WDK's ARM additions)

From a command prompt in this directory:

```
"C:\Program Files (x86)\Microsoft Visual Studio\2017\Community\MSBuild\15.0\Bin\MSBuild.exe" Woa64Display\Woa64Display.vcxproj -p:Configuration=Release -p:Platform=ARM64 -p:SolutionDir=%CD%\
```

The driver (and its INF, where it has one) is written to `build\ARM64\Release`. No catalog is generated (the 16299
Inf2Cat has no ARM64 target). For the phone image the drivers are signed with the adaptation kit's OEM test
certificate and put into OEM packages; akios does both.

## License

BSD-2-Clause-Patent
