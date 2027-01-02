# Thanks and third-party notices

MediaNavCarPlay would not exist without the people who shared their work first. Thank you all!

## Followed by our code

The CarPlay session (`air.c`, `sound.c` and `mic.c` in `cpsess`) and the link to the iPhone (`cpauth/iap.c`) are new C code that follows these projects. That is why this repository is licensed under GPL-3.0.

| Project | Licence | Used for |
|---|---|---|
| [EntryNav2-CarPlay](https://github.com/oguzkarcan/EntryNav2-CarPlay), © 2026 Oğuz Karcan | GPL-3.0-or-later (the version we used, commit `6ab8a7c`) | Pairing, session, messages, sound formats |
| [DiPlay](https://github.com/shihabal3amri/DiPlay), © DiPlay contributors | GPL-3.0 | The same, and wired CarPlay |
| [xcertplay](https://github.com/shilapi/xcertplay) | GPL-3.0 | Origin of DiPlay |
| [LIVI](https://github.com/f-io/LIVI), © 2025-2026 Lasse Heitgres | GPL-3.0-or-later | Origin of xcertplay |

The licence of EntryNav2-CarPlay has changed between versions. Check it before taking over anything newer.

## Learned from

No code of these projects is included.

- [window-ce-mips-carplay-starter](https://github.com/cluth17/window-ce-mips-carplay-starter) (MIT): how to build programs for Windows CE on MIPS with LLVM, and proof that this processor can decode the video of CarPlay in time. Our first versions used its linker, headers and decoder. The present ones are our own
- [MediaNav-to-Evolution-Upgrade](https://github.com/m-a-x-s-e-e-l-i-g/MediaNav-to-Evolution-Upgrade): how the software of the Media Nav works
- [AllPlay](https://github.com/UnmetDecade/AllPlay), [SyncPlay](https://github.com/dcibabyyy/SyncPlay), [ChairPlay](https://github.com/NumberOneBot/ChairPlay), [entry-carplay](https://github.com/deathwalker80/entry-carplay) and [Entrynav2-wired-carplay-no-wifi-port](https://github.com/zukica/Entrynav2-wired-carplay-no-wifi-port): other CarPlay receivers
- [medianav-android-auto](https://github.com/EllieCZSK/medianav-android-auto) (MIT): what the video hardware of the unit can do, and that its USB chip can be borrowed from the factory software
- [usbmuxd and libimobiledevice](https://libimobiledevice.org): the connection to the iPhone over USB
- [node-CarPlay](https://github.com/rhysmorgan134/node-CarPlay) and [pycarplay](https://github.com/electric-monk/pycarplay): early CarPlay research
- Linux: the USB hardware and the display of the Alchemy processor

## Used for building and testing, not included

| Project | Licence |
|---|---|
| [Mbed TLS](https://github.com/Mbed-TLS/mbedtls), part of the built programs | Apache-2.0 or GPL-2.0-or-later |
| [LLVM](https://llvm.org) | Apache-2.0 with LLVM exceptions |
| [Unicorn](https://www.unicorn-engine.org) | GPL-2.0 |
| [PyAV](https://github.com/PyAV-Org/PyAV), [Pillow](https://python-pillow.org), [cryptography](https://cryptography.io) | BSD-3-Clause, MIT-CMU, Apache-2.0 or BSD-3-Clause |

## Trademarks

Apple, iPhone and CarPlay are trademarks of Apple Inc. Renault, Dacia, Nissan and Media Nav belong to their owners. This project is not connected to any of them.

## Pictures

The pictures in `docs/images` that show the menu of the car are screenshots of the head unit. That menu belongs to its makers and does not fall under the licence of this project.
