# cpsess

The CarPlay program. Builds `cplive.exe`.

| File | Purpose |
|---|---|
| `cplive.c` | The main program |
| `net.c` | Network over USB: IPv6, UDP and TCP |
| `air.c`, `plist.c`, `ed25519.c` | Pairing, session and messages |
| `live.c` | Picture, touch, steering wheel buttons and switching to the car's own menu |
| `sound.c`, `mic.c` | Speakers and microphone |
| `install.c` | The window with Install and Uninstall, and working from the unit without a stick |
| `layer.c` | Shows the picture in a layer of the display chip |
| `h264.c`, `h264_tables.h` | The video decoder, written from the standard ITU-T H.264 |
| `values_mips.S` | The part of the decoder that reads bits, for the processor of the unit |
| `colour.c` | The colours of the screen, computed by the processor |
| `video_chip.c` | The part of the decoder that lets the video chip draw blocks from earlier pictures |
| `share.c` | Runs the video chip next to the processor, checks its work and repairs it |
| `convert.c` | The chip turns the decoded picture into the colours of the screen |
| `busy.c` | Which programs use the processor, and the navigation lets CarPlay go first |
| `make_icon.py`, `icon.h` | The icons |
| `tls_config.h` | What we use of Mbed TLS |
| `build.py` | Builds `cplive.exe` |
