# Dell XPS 13 9320 (SKU 0AF3): sdwacpi output

`sdwacpi.txt` and `sdwacpi.json` are the output of `tools/sdwacpi` on a
Dell XPS 13 9320 (SKU 0AF3, Alder Lake-P, audio `8086:51c8`) running
NextBSD 27.0, read live from the firmware tables:

```sh
cd tools/sdwacpi && make
./sdwacpi -s /root/e39/dumps/raw > sdwacpi.txt   # also saves the raw dump
./sdwacpi -j > sdwacpi.json
```

The raw ACPI tables are not in the repository. The dump saved with `-s`
(the `*.dat` tables, `combined.aml`/`combined.dsl`, `nvs.txt` and
`system.txt`) replays the same output on any machine:

```sh
make check DUMP=/path/to/raw
```

## What the firmware says

- SoundWire controller `\_SB_.PC00.HDAS.SNDW`: `mipi-sdw-master-count` 4,
  so links 0-3 are declared. `SNDW._INI` patches the `_DSD` from NVS, and
  sets `intel-quirk-mask` 0x2 (BUS_DISABLE) on link 3. The **link mask is
  0x7** (links 0-2). Without evaluating `_INI` (`sdwacpi -n`) the table
  defaults give 0xf.
- `_INI` also changes `intel-sdw-doais` from 1 to 3 on every link. The
  clocks are as the table has them: `intel-sdw-ip-clock` 38.4 MHz, bus
  clock 4.8 MHz, 48 kHz frames, 50 rows x 4 columns.
- Peripherals:
  - link 0: `025d:0714` RT714, unique ID 0, SDCA. Source ports 0x54
    (DP2, DP4, DP6). Endpoint 0 is 4 channels, 48 kHz, 24-in-32-bit,
    channel mask 0x33.
  - link 1: `025d:1316` RT1316, unique ID 1. Sink ports 0xa (DP1, DP3),
    source ports 0x54. Endpoint 0 is 2 channels, 48 kHz.
  - link 2: `025d:1316` RT1316, unique ID 0, with the same ports and
    endpoint as link 1.
- NHLT (753 bytes) has **no DMIC endpoint**. Its two endpoints are SSP
  (I2S) render and capture, device `ae30` (Bluetooth), on virtual bus 2.
  The microphones are on the RT714 SoundWire endpoint, not on the PCH
  DMIC.

## Still to check

The comparison with Linux on the same unit (the `dmesg` link mask and
`/sys/bus/soundwire/devices`) waits for the T22 captures.
