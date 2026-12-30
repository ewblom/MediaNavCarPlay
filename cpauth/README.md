# cpauth

Everything needed to sign in to the iPhone as a CarPlay car. Part of `cplive.exe`, see `cpsess`.

| File | Purpose |
|---|---|
| `mux.c` | usbmux, the connection over USB |
| `lock.c` | Pairing and TLS |
| `identity.c` | Makes `identity.bin`, the private keys of your own unit |
| `iap.c` | iAP2: identification and sign-in |
| `chip.c` | The Apple authentication chip of the head unit |
| `rt.c`, `sys`, `tls_config.h` | What Mbed TLS needs on Windows CE |
| `build.py` | The build steps, used by `cpsess/build.py` |
