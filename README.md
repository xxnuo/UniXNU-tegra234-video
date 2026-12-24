# UniXNU-tegra234-video

Standalone Jetson AGX Orin (Tegra234) hardware video decode/encode stack for UniXNU macOS 27.x:
- `core/`: Host-testable `host1x08` CDMA/syncpoint/opcodes, `NVDEC@15480000` RISC-V bootrom (reading carveout base from `MC@0x02c10c0c`), `NVENC@154c0000` Falcon/`NVC7B7` helper, and `NVC7B0` command/picparams builder + block-linear GOB untiler.
- `kext/`: `OrinHost1x`, `OrinNvdec` (`IOUserClient` + optional `IOAVD*DecodeCapabilities`), and `OrinNvenc` IOKit drivers (all gated on `orin-video=1`).
- `userspace/`: `libtegra234video` direct C API, H.264 Annex-B parser, and `orin-vdec-cli`.
- `videotoolbox/`: `OrinVideoToolbox.bundle` (`CMClassImplementations`, `VTRating=400`) + `VTRegisterVideoDecoderWithInfo` bridge.

Build & run host unit tests:
```sh
make test cli
```
