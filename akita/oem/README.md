# akita/oem

What `ak --target woa64 ffu` turns into akita's Windows image, besides the drivers ([..](..)) and Microsoft's packages.

| File | What |
| --- | --- |
| akita.DeviceLayout.pkg.xml, DeviceLayout.xml | the image's partitions (EFIESP, DPP, MainOS, Data) and 4096-byte sectors, as UFS has them; Data's partition GUID (below) |
| akita.OEMDevicePlatform.pkg.xml, OEMDevicePlatform.xml | the device platform ID (Google.akita) and the minimum disk size |
| akita.Woa64Display.pkg.xml | the display driver: its INF staged into the driver store, the .sys listed again so it is in the package |
| akita.Woa64Wdt.pkg.xml | the watchdog feeder: a boot-start service (no INF), its service key; `MonitorHandoff` = 1 tells the bring-up EL2 monitor to stop its own kicks |
| akitaFM.xml | the feature manifest FeatureMerger merges (ak fills in `@PKGS@`) |
| OEMInput.xml | ImageApp's input (ak fills in the two feature manifests) |
| BCD | the boot configuration ak puts into the EFIESP image (below) |

PkgGen builds the packages with owner AkiWP, version 10.0.14901.0. The driver package needs Windows Sandbox (staging an
INF into an offline driver store fails on the host); ak runs every packaging step there.

## BCD

ImageApp's BCD with these changes to the Windows Loader entry ({7619dcc9-fafe-11d9-b411-000476eba25f}), made by
[../../tools/bcd-nodebug.ps1](../../tools/bcd-nodebug.ps1) (elevated bcdedit on a copy):

- `debug off`, `bootdebug off`: no kernel debugger transport
- `testsigning on`, `nointegritychecks on`: test- and development-signed binaries load
- `bootstatuspolicy IgnoreAllFailures`, `recoveryenabled No`: no failed-boot counting or recovery sequence

To make it again: take `EFI\Microsoft\boot\BCD` out of a fresh image's EFIESP (`mcopy -i EFIESP.img
::/EFI/Microsoft/boot/BCD BCD`) and run `bcd-nodebug.ps1 -Bcd <copy>` in an elevated PowerShell.

## Partition GUIDs

Only the partitions' contents are flashed, never the FFU's GPT, so the phone keeps its own partition GUIDs, and
two things in the image must name them:

- the BCD names MainOS and EFIESP by GUID (the phone's: `1b3fdda8-cfe1-4472-8a9f-86cf2bb1f53e` and
  `381840ae-7e45-4d49-83bf-cf0d5a3b8e54`). ImageApp chooses these protected partitions' GUIDs itself (DeviceLayout
  cannot set them) and they differ from the phone's; replacing the BCD with this one is what makes that harmless.
- MainOS mounts Data by its GUID: DeviceLayout.xml pins it (`<Id>`, the phone's `8bb341a3-0d44-4a73-9f04-2aa3b1c2e26d`),
  and `ak images` refuses an FFU whose Data GUID differs.

The phone's GPT was given these GUIDs with `../../tools/gpt-setguid.py` (they are an earlier FFU's).
