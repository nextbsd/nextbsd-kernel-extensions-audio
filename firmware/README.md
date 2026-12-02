# firmware

Intel Sound Open Firmware files, taken unchanged from
[thesofproject/sof-bin](https://github.com/thesofproject/sof-bin) release
**v2.2.6** (`sof-bin-v2.2.6.tar.gz`, SHA256
`9322c2a7636d02845c3b26984d58ab8f78d63ff4c766d084c3196a585e000905`).

| File | From the release | SHA256 | Used by |
|---|---|---|---|
| `intel/sof/sof-adl.ri` | `sof-v2.2.6/intel-signed/sof-adl.ri` | `294e5a51b1d3fc4ceda57780927c2a2ec95bb5d23477f879a9fb648c6c01cb30` | IntelSOFAudio.kext: the DSP firmware, loaded with firmware(9) as `intel/sof/sof-adl.ri` (`hw.sof.fw_name`) |
| `intel/sof/sof-adl.ldc` | `sof-v2.2.6/sof-adl.ldc` (a link to `sof-tgl.ldc`) | `77a592bde9251d10c7d929b8bf2245d6deae75296dc039c62bdc7c881f92dadb` | `sof-logger -l`: the dictionary that decodes the firmware's trace |
| `intel/sof-tplg/sof-adl-rt1316-l12-rt714-l0.tplg` | `sof-tplg-v2.2.6/` | `5b174dacc47ff1d2eaf9bcc69c129f402cc547c002ed5b278e2cebe3bdaf8ec8` | `tools/tplg2c.py`: source of `IntelSOFAudio/src/sof_tplg_adl_sdw.c` (RT1316 on links 1+2, RT714 on link 0) |
| `intel/sof-tplg/sof-adl-nocodec.tplg` | `sof-tplg-v2.2.6/` | `6da98f9133266b2481c7cfe26cd4b80b0834b9de60e45a8b131c137f065c1231` | `tools/tplg2c.py`: source of `IntelSOFAudio/src/sof_tplg_adl_nocodec.c` (the loopback test pipelines) |
| `intel/LICENCE.Intel` | `LICENCE.Intel` | `80169325f69cf8288ff225b590ca4bf2e8e2a15759076616fae0bfe2610427c9` | shipped with the firmware |

The topologies are compiled into the kext, so the build bundles only
`intel/sof/` and `intel/LICENCE.Intel`, into
`IntelSOFAudio.kext/Contents/Resources/firmware/intel/`, where firmware(9)
finds `intel/sof/sof-adl.ri` for the loaded kext.

To move to another sof-bin release, replace the files from that release,
update the table, and regenerate the two `sof_tplg_adl_*.c` files with
`tools/gen-tplg.sh`.
