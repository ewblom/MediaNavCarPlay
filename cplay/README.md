# cplay

Kernel driver (`cplay.dll`, device `CPL1:`) that borrows the USB chip of the head unit and gives a program direct access to the iPhone's CarPlay connection. It works on units with an Au13xx processor and refuses any other. It writes nothing to the unit, and removing it gives the iPhone back to the factory software.

| File | Purpose |
|---|---|
| `cplay.c`, `cplay.h` | The driver and its interface |
| `ehci.c` | Controls the USB chip itself, and borrows it from the software of the unit while nothing else is plugged in |
| `usbware_id.h` | The version of `USBware.dll` that was tried in a car. For any other the installer warns first |
| `usbware.py` | Shows which version is in an `NK.BIN` |
| `build.py` | Builds `cplay.dll` |
