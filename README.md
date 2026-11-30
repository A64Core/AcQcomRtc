# AcQcomRtc

Qualcomm PM8xxx RTC and SDAM offset `IORTC` kernel extension for [A64Core](https://github.com/A64Core/A64CorePkg).

> [!WARNING]
> `AcQcomRtc` is in early alpha development and is not yet finalized.

## Build

Requires macOS with Xcode / Command Line Tools and `make`.

```bash
make            # Build build/AcQcomRtc.kext
make fmt-check  # Check code formatting
make clean      # Remove build/
```

## Credits

- [Linux](https://github.com/torvalds/linux) -- Qualcomm PM8xxx RTC and SPMI SDAM register reference (`drivers/rtc/rtc-pm8xxx.c`, `drivers/nvmem/qcom-spmi-sdam.c`, `GPL-2.0-only`).

## License

GNU General Public License v2.0 only (`GPL-2.0-only`). See [LICENSE](LICENSE).
