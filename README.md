# woa64

Windows on ARM64 for AkIOS' phones: Windows 10 Mobile (build 14901, ARM64) on the akitawoa64 UEFI firmware. This
repository has what goes into the Windows image beyond Microsoft's own packages: our drivers, the OEM package
definitions and the image's inputs. akios builds all of it (`ak --target woa64 drivers`, `ffu`, `images`, `flash`; see
akios' docs/woa64.md, which also lists the Visual Studio, SDK and WDK versions).

| Directory | What |
| --- | --- |
| [akita](akita) | Google Pixel 8a: drivers (Woa64Display, Woa64Wdt, Woa64Ufs) |
| [akita/oem](akita/oem) | its OEM packages, feature manifest, ImageApp input and BCD |
| [tools](tools) | used by `ak`: FFU splitting, feature manifest filtering, the PhoneFM repack, BCD editing |

Microsoft's packages and tools (the 14901 adaptation kit, the WDK's imaging tools) are not here and are never
committed: each developer brings their own.

## License

BSD-2-Clause-Patent
