# AIPC ESP32-S3 USB Booter

ESP-IDF prototype for using an ESP32-S3 as a USB Host that talks to the
AK7802 BootROM USB boot protocol used by `catme0w/aipc-os`.

The target device enumerates as `0471:0666`, vendor class, USB full-speed.
Commands and download data go to EP3 OUT (`0x03`); uploads come from EP2 IN
(`0x82`). The command frame layout and opcodes are ported from:

- `tools/usbboot/src/ak7802_usbboot/protocol.py`
- `tools/usbboot/src/ak7802_usbboot/transport.py`
- `docs/bootrom/usb-boot.md`

Reference repository inspected at commit `b1790db`.

## Hardware

- ESP32-S3 native USB D-: GPIO19
- ESP32-S3 native USB D+: GPIO20
- ESP32-S3 must act as USB Host and provide real 5 V VBUS to the AK7802 side.
- Use an external USB power switch if possible. Set
  `CONFIG_AIPC_VBUS_ENABLE_GPIO` to the switch enable pin in `menuconfig`.
- Put the AK7802 into USB boot mode by pulling DGPIO[2] high before power-on.

AK7802 BootROM has a data-toggle bug after repeated sessions. This firmware
installs the ESP-IDF host stack with `root_port_unpowered = true` and powers
the root port after a short off period. A real VBUS switch makes that reset
path reliable.

## Build

Enter an ESP-IDF environment, then:

```sh
idf.py set-target esp32s3
idf.py menuconfig
idf.py build flash monitor
```

If your ESP-IDF version uses the USB Host library as a managed component, add
it once:

```sh
idf.py add-dependency espressif/usb
```

For ESP-IDF v6.x, the project already declares this dependency in
`main/idf_component.yml`:

```yaml
dependencies:
  espressif/usb: "*"
```

## First Test

The default firmware is probe-only. It waits for `0471:0666`, claims interface
0, reads 4 bytes from address `0x00000000`, and expects:

```text
06 00 00 EA
```

That matches the `ak7802-usbboot --wait` readiness probe in `aipc-os`.

## Tracing Sent Bytes

To trace what the ESP32-S3 firmware actually submits to the USB Host driver,
enable this in `idf.py menuconfig`:

```text
AIPC booter -> Trace actual EP3 OUT transfers before USB Host submit
```

Then build/flash/monitor. Each EP3 OUT transfer is logged before
`usb_host_transfer_submit()`, split into 64-byte full-speed packet-sized
chunks. `AIPC_TRACE_USB_OUT_MAX_BYTES` limits how much of each transfer is
printed; set it to `0` for no per-transfer limit.

This is firmware-side tracing. To see physical bus tokens, retries, ACK/NAK,
or electrical-level behavior, use a USB protocol analyzer.

## Uploading A Payload

Replace `main/payload.bin` with the binary you want to upload, then enable:

- `CONFIG_AIPC_UPLOAD_PAYLOAD`
- optionally `CONFIG_AIPC_EXECUTE_AFTER_UPLOAD`

The default upload address is `0x48000240`, matching `aipc-os` DDR-init and
coldboot stubs. Avoid `0x48000200..0x4800023F`; AK7802 EP3 RX DMA overwrites
that window.

For DDR payloads at `0x30000000+`, first upload and execute a returning DDR
init stub, then upload the larger image, same flow as `aipc-os`:

```text
write ddr_init_stub -> 0x48000240
exec  0x48000240 and wait for BootROM to resume
write bootloader/kernel -> DDR address
exec  bootloader entry
```

Unlike the PyUSB tool, ESP-IDF currently does not support per-transfer USB
timeouts in the same way, so returning stubs should either use a known worst
case delay before probing again or signal completion out-of-band.

## aipc-os IPL Flow

`catme0w/aipc-os` also provides the coldboot IPL under
`boot/coldboot/ipl`, but that payload is not loaded like a simple L2 SRAM
stub. The reference script `boot/coldboot/ipl/tools/usbboot_run.py` does:

```text
probe BootROM
write ddr_init_*.bin -> 0x48000240
execute 0x48000240 and wait for BootROM to resume
run NAND init register pokes
write ipl.bin -> 0x30038000
execute 0x30038000
```

This firmware has a matching mode:

```text
AIPC booter -> Run aipc-os coldboot IPL flow
AIPC booter -> Target aipc-os firmware version
```

This mode only mirrors the USB BootROM transfer sequence from
`usbboot_run.py`. It does not inspect or validate what `ipl.bin` does after
execution.

It embeds:

```text
main/ddr_init.bin
main/ipl.bin
```

Build those files in a local `aipc-os` checkout:

```sh
make -C tools/ddr-init/stub
make -C boot/coldboot/ipl
```

Then copy the chosen DDR init stub and IPL payload into this ESP-IDF project:

```sh
copy tools\ddr-init\stub\ddr_init_v1_58_2.bin X:\aipc-booter\main\ddr_init.bin
copy boot\coldboot\ipl\ipl.bin X:\aipc-booter\main\ipl.bin
```

For firmware `1.88`, copy `ddr_init_v1_88.bin` instead, and select the same
firmware version in `menuconfig`. Enable `AIPC_IPL_SKIP_NAND_INIT` when you
want the ESP32-S3 flow to mirror `usbboot_run.py --skip-nand-init`.
<<<<<<< Updated upstream
=======

## License

MIT License. See [LICENSE](LICENSE).

## Acknowledgements

Thanks to catme0w and the `catme0w/aipc-os` project for guiding me through many of these mysteries.
Much of this project's implementation is based on his `usbboot_run.py`, and his research made it possible to get this far.
>>>>>>> Stashed changes
