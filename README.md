# MediaNavCarPlay

Wired Apple CarPlay for the factory Media Nav head unit, over the normal USB cable. No dongle, no changed firmware, and the car's own menu keeps working.

| The CarPlay button in the car's menu | Connecting |
|---|---|
| ![The menu of the car with a wide CarPlay button below the tiles](docs/images/menu.png) | ![Start screen with the text Starting CarPlay](docs/images/start.png) |
| **Installing from a USB stick** | **Done** |
| ![Window with the buttons Install, Uninstall and Close](docs/images/install.png) | ![Window with the text CarPlay is installed](docs/images/installed.png) |

## What works

- Picture and touch, at 20 pictures a second. The video chip of the unit helps with the decoding
- Music, directions, phone calls and Siri, through the speakers and the microphone of the car
- The buttons on the steering wheel. **Mode** turns to the next page of CarPlay, or goes back to its home screen
- Switching between CarPlay and the car's menu, and starting when you plug in the iPhone

## Supported head unit

> [!WARNING]
> Experimental. Developed and tested on **one unit in one car**. Everything else is at your own risk.

| | The unit it was made on |
|---|---|
| Car | Renault Clio 4, 2017 |
| Head unit | Media Nav Evolution, made by LG (platform name `RenaultULC`, also known as ULC2) |
| Screen | 800x480 touch screen |
| Processor | AMD Alchemy Au1300 family (MIPS32), one core |
| Memory | 231 MB for Windows |
| System | Windows CE 6.0 |
| **Software version** | **7.0.5** |
| Menu (`AppMain`) | 02.16.17195 |
| Controller (`MicomManager`) | 7.0.5.0220 |
| Bluetooth | 03.24.17419 |
| iPod | 5.1.2 |
| Reversing camera | 7.0.1 |
| Upgrade program | 02.18.17222 |

**Which Media Nav do I have?** Look under **Settings**, **System**, **System version**. There are three generations. They look alike, but are different units:

| Generation | System version | Runs on | This project |
|---|---|---|---|
| 1, Media Nav | 4.1.0 or lower | Windows CE | No |
| **2, Media Nav Evolution** | **5.x to 9.1.3** | **Windows CE** | **7.0.5 works. Other versions: not tried yet** |
| 3, Media Nav Evolution 2 | 1.0.x | Linux | No, and not needed: it has CarPlay itself |

This is what owners report, not information from the maker. A first generation unit that was converted to Evolution software can show a version such as 7.0.5.MD. That is not supported either.

**Will it work on mine?**

- **The same software version (7.0.5):** probably, also in other cars with this unit. It has not been tried.
- **Another version of the second generation**, such as 9.1.3: nobody tried it yet. The driver only needs the same hardware, so it may work. The installer warns you first and lets you choose. [You can help](docs/GET_NK_BIN.md) by telling how it went. One thing is not known yet: whether that version also starts CarPlay by itself. On 7.0.5 the unit runs `DevHealth60.exe` at every start if that file is there, and CarPlay uses that name. If 9.1.3 does not, it needs another way to start.
- **A car with a reversing camera:** not tested with a real camera. CarPlay is made to step aside for it.

## How it works

```mermaid
flowchart LR
    I[iPhone] <-->|USB cable| D["cplay.dll<br/>driver"]
    subgraph H [Head unit]
        D <--> P["cplive.exe<br/>the CarPlay program"]
        P --> S[Screen]
        P <--> A[Speakers and microphone]
        T[Touch and wheel buttons] --> P
        C[Apple sign-in chip] <--> P
    end
```

1. **Connect.** The driver borrows the USB chip of the unit and switches the iPhone to CarPlay mode.
2. **Sign in.** The unit already has an Apple chip for iPods. It proves to the iPhone that this is a real accessory.
3. **Stream.** The iPhone draws the CarPlay screen and sends it as video, with the sound next to it. The program decodes and shows it.
4. **Send back.** Touches, buttons and the microphone go to the iPhone.

More about each step, with diagrams: [How it works](docs/HOW_IT_WORKS.md).

## Install

You need a USB stick (FAT32 or exFAT). Nothing has to be installed on your computer.

1. Download `MediaNavCarPlay.zip` from [Releases](https://github.com/ewblom/MediaNavCarPlay/releases) and unpack it on the stick. `ULC2_recovery.exe` has to be in the main folder of the stick.
2. Plug the stick into the head unit while its menu is on. A window appears: choose **Install**. The first time, the unit makes private keys of its own. That can take a few minutes.
3. Take out the stick and switch the car off. Wait until the screen of the unit is dark, then start the car.
4. Plug in your iPhone.

Installing adds one program (`\Storage Card3\DevHealth60.exe`) and one folder (`\Storage Card3\CarPlay`). It replaces no factory file, and **Uninstall** in the same window deletes both. On a software version that nobody tried yet it asks first, and on a unit with other hardware it changes nothing. [Why that window appears by itself](docs/HOW_IT_WORKS.md#starting-and-installing).

## Build

Only for changing the code:

- Windows, and Python 3.12
- A Rust toolchain, for its linker
- [LLVM](https://github.com/llvm/llvm-project/releases) in `buildkit/llvm`, and the source of [Mbed TLS 3.6](https://github.com/Mbed-TLS/mbedtls/releases) in `buildkit/mbedtls`

`python make_stick.py D:` builds what changed and puts it on the stick in drive D:. `python make_stick.py zip` makes the zip instead. By hand: `python cplay/build.py` and `python cpsess/build.py`.

`python check.py` looks for mistakes in the code and dead links in the documents. GitHub does the same for every change.

**Another software version?** [This guide](docs/GET_NK_BIN.md) shows how to get the system image from your unit and compare it with the version that was tried.

## Folders

| Folder | Purpose |
|---|---|
| [`cplay`](cplay) | The driver that gives a program access to the iPhone over USB |
| [`cpauth`](cpauth) | Connection to the iPhone: usbmux, pairing, TLS, iAP2 and sign-in |
| [`cpsess`](cpsess) | The CarPlay program: network, video decoder, picture, touch, sound, microphone, buttons and installer |
| [`wince`](wince) | Header, function list and linker for Windows CE |
| [`docs`](docs) | How it works |

## Safety

Install and try it only while parked. A fault in a driver can freeze the unit until the car is switched off and on.

Keys and factory files are not part of this repository or the zip. Never publish `identity.bin`, `pairing.bin` or `airplay.bin`: whoever has them counts as a device your iPhone trusts.

## Thanks

This project stands on the work of others, above all [window-ce-mips-carplay-starter](https://github.com/cluth17/window-ce-mips-carplay-starter), [EntryNav2-CarPlay](https://github.com/oguzkarcan/EntryNav2-CarPlay), [DiPlay](https://github.com/shihabal3amri/DiPlay), [xcertplay](https://github.com/shilapi/xcertplay), [LIVI](https://github.com/f-io/LIVI) and [MediaNav-to-Evolution-Upgrade](https://github.com/m-a-x-s-e-e-l-i-g/MediaNav-to-Evolution-Upgrade). Everyone we owe thanks to is listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Licence

[GPL-3.0](LICENSE). Not made or approved by Apple, Renault, Dacia, Nissan or LG. CarPlay and iPhone are trademarks of Apple Inc.
