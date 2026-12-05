# tools

| File | What |
| --- | --- |
| ffu2parts.py | splits a version 1 FFU (one store) into raw images of its EFIESP, DPP, MainOS and Data partitions, using the GPT inside |
| fm-noguest.py | removes the ARM32 guest packages from a Microsoft feature manifest |
| phonefm/Microsoft.PhoneFM.pkg.xml | repacks the kit's MicrosoftPhoneFM.xml (without the guest packages) as Microsoft.PhoneFM.cab |
| bcd-nodebug.ps1 | edits a copy of the image's BCD for bring-up (see ../akita/oem/README.md) |
| gpt-woa64.py | akita: computes the GPT with the AkIOS partitions after `userdata` replaced by MainOS, Data and EFIESP (../akita/README.md, Partitions) |
| gpt-setguid.py | computes a GPT with one entry's unique GUID changed (to give a partition the FFU's GUID) |

The two GPT tools only read GPT copies and write new ones to files, after checking that nothing else changes;
writing them to the phone is a separate, deliberate step.
