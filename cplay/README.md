# cplay

Kernel driver (`cplay.dll`, device `CPL1:`) that joins the USB software of the head unit while it runs and gives a program direct access to the iPhone's CarPlay connection. It compares the USB software with the known version first and refuses any other. It writes nothing to the unit, and removing it gives the iPhone back to the factory software.

| File | Purpose |
|---|---|
| `cplay.c`, `cplay.h` | The driver and its interface |
| `usbware_id.h` | The version of `USBware.dll` that the driver knows |
| `usbware.py` | Shows which version is in an `NK.BIN`, and looks for the places that the driver needs in another version |
| `build.py` | Builds `cplay.dll` |
