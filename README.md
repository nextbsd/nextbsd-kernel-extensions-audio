# nextbsd-kernel-extensions-audio

Audio kernel extensions for NextBSD: drivers for modern laptop audio that the
FreeBSD-derived `snd_hda` driver cannot reach. These ship as kext bundles in
`/System/Library/Extensions`, like the drivers in
[nextbsd-kernel-extensions](https://github.com/nextbsd/nextbsd-kernel-extensions)
and [nextbsd-kernel-extensions-graphics](https://github.com/nextbsd/nextbsd-kernel-extensions-graphics).

The first target is **Intel Sound Open Firmware (SOF) with SoundWire codecs**: the
audio DSP in Intel laptops from Tiger Lake on, with speakers and microphones on a
SoundWire bus instead of an HDA codec. The first machine is the Dell XPS 13 9320
(Alder Lake, SKU 0AF3: two Realtek RT1316 amplifiers on SoundWire links 1 and 2,
a Realtek RT714 microphone codec on link 0, no headphone jack). Without these
drivers, NextBSD finds the HDA controller and no sound device.

Plan and design: [the wiki](https://github.com/nextbsd/nextbsd-kernel-extensions-audio/wiki).

## Licensing

- **This repository is BSD-2-Clause** (see [LICENSE](LICENSE)). New code written
  for NextBSD carries that licence and Joseph Maloney's copyright.
- **Code derived from Linux files that are dual-licensed `GPL-2.0-only OR
  BSD-3-Clause`** (most of the Linux SOF driver and SoundWire bus, copyright Intel
  Corporation and others) is used under its **BSD-3-Clause** option. Such files keep
  their original copyright notices and licence text, add a line saying they were
  modified for NextBSD, and carry an SPDX identifier saying which licence applies.
- **No code from GPL-only Linux files** (for example the `sof_sdw` machine driver,
  `sound/soc/sdw_utils`, the Realtek SoundWire codec drivers, or the ASoC core). They
  may be read as a reference for hardware behaviour, but what lands here is written
  for NextBSD.
- **Firmware and topology files** are not our code. They live under `firmware/`, each
  vendor's next to its own licence (see [firmware/README.md](firmware/README.md)).

The SOF maintainers made the SOF drivers permissive on purpose, to allow ports
like this one ([thesofproject discussion #9506](https://github.com/orgs/thesofproject/discussions/9506)).

## Layout

- `common/`: decode code that the tools and the kernel share. It covers the
  SoundWire `_ADR` layout and DisCo property names (`sdw_adr.h`), the Intel
  link-mask rule (`sdw_intel_acpi.c`), SDCA control addresses (`sdw_sdca.h`)
  and the NHLT decoder (`nhlt.c`).
- `tools/sdwacpi/`: prints what the firmware says about SoundWire audio. That
  is the SNDW `_DSD`, the link mask, the peripheral `_ADR`s, the NHLT
  endpoints and the DMI/PCI identity, as text or JSON (E39 T1).
- `IntelSOFAudio/`: `sof(4)`, the audio DSP driver (E39 T3–T7, T19), and the
  SoundWire bus (T8–T10): the bus core (`sdw_bus.c`), DisCo from ACPI
  (`sdw_acpi.c`), the Intel/Cadence master (`sdw_intel.c`, `sdw_cdns.c`), one
  `intelsdwN` device per link with an `sdwM` device per peripheral, and a
  regmap with SoundWire paging, MBQ and SDCA addressing (`sdw_regmap.c`).
  It ships as one kext, `IntelSOFAudio.kext` (`org.nextbsd.driver.IntelSOFAudio`),
  with the RT1316/RT714 codec drivers (T11/T12), pcm(4) and the sof-bin
  firmware inside.
- Packaging (E39 T21): CI wraps the module with `tools/ko2kext.sh`, takes its
  IOPCIPrimaryMatch personality from `MODULE_PNP_INFO` with
  `tools/gen-sof-personalities.sh`, stamps the kernel ABI with
  `tools/stamp-kernel-abi.py`, applies `data/osbundlerequired.tsv` and checks
  every symbol resolves. A `main` build publishes `audio-kexts-amd64.tar.gz`
  to the `continuous` release, which nextbsd-pkg packages as
  `NextBSD-kernel-extensions-audio`.
- `tools/tplg2c.py`, `tools/gen-tplg.sh`: turn the pinned SOF topology
  (`.tplg`) into the static C tables `sof(4)` replays after `fw_ready`
  (`IntelSOFAudio/src/sof_tplg_*.c`, E39 T6). There is no topology parser in
  the kernel. The `.tplg` is read with `tplgtool2.py` from
  thesofproject/sof-test (BSD-3-Clause), which is not copied here.
- `tools/tonecheck/`: fits a sine tone to a raw S32_LE recording and prints
  the correlation; used with `dev.sof.N.pcm_test` and `dev.sof.N.pcm_capture`
  (E39 T7).
- `tools/ossplay/`: plays raw S16_LE through an OSS device at a set rate
  (NextBSD has no audio player in base; E39 T14 tests).
- `tests/sdca/`: unit test of the SDCA address encoding (run by CI).
- `tests/data/`: reference output from real machines.
