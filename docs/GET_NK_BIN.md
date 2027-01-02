# Getting NK.BIN from your head unit

**You do not need this to install CarPlay.** It is for finding out why a unit is not supported, for debugging, and for adding support for another version.

The driver calls the USB software of the unit, `USBware.dll`, at fixed places, so it works with one version of it. That file is part of Windows CE and cannot be copied by itself, but it is inside `NK.BIN`, the system image that every unit keeps as a normal file.

You need a USB stick (FAT32 or exFAT) and about 10 minutes. Stay parked, with the ignition on.

> [!CAUTION]
> Only **copy** `NK.BIN`. Never move, rename, change or delete anything on the unit: it may not start again.

```mermaid
flowchart LR
    A["Settings<br/>System<br/>System version"] --> B["Touch the<br/>5 places"]
    B --> C["First code<br/>OK"]
    C --> D["Second code<br/>OK"]
    D --> E["Windows desktop"]
    E --> F["Copy NK.BIN<br/>to the stick"]
    F --> G["Car off and on"]
    G --> H["usbware.py<br/>on your computer"]
```

## 1. Open the hidden keypad

In the menu of the car, open **Settings**, then **System**, and on the second page of the list **System version**.

Then touch these five places, one after the other. Nothing on the screen shows them.

![The screen with five places: 1 top left, 2 bottom, left of the middle, 3 top right, 4 top middle, 5 bottom right](images/touch.png)

A keypad appears after the fifth. If it doesn't, start again at 1.

## 2. Open the Windows desktop

The codes depend on the software version, which is on the screen you just opened.

| Software version | First code | Second code |
|---|---|---|
| up to 8.0.5 | `0362` | `6971` |
| 9.1.1 and 9.1.3 | `2383` | `9065` |

1. Type the first code and tap **OK**. It turns test mode on.
2. Delete the four digits.
3. Type the second code and tap **OK**. It closes the menu and opens the Windows desktop.

The first code is a switch: the second time it turns test mode **off** again. If the second code does nothing, enter the first one once more and then the second.

The codes for 9.1.1 and 9.1.3 come from owners and were [used on a unit with 9.1.3](https://github.com/EllieCZSK/medianav-android-auto/blob/HEAD/docs/phase0-on-the-car.md) by another project. We have not tried them. According to them, 9.1.x may also need an empty file named `mcmtest_activate_4nng.ini` in the main folder of the USB stick, plugged in before you type the codes.

> [!WARNING]
> Do not try other codes. If a window named **MicomManager** opens, touch nothing in it: one of its buttons erases all settings. Switch the car off and on.

## 3. Copy NK.BIN to the stick

1. Plug the USB stick into the unit.
2. On the desktop, double tap **My Device**, then **Storage Card**.
3. Tap **NK.BIN** once (it may be shown as `NK`, 15 MB) and choose **Copy** in the **Edit** menu, or hold your finger on the file until a menu appears.
4. Go back to **My Device** and open **MD**. That is the USB stick.
5. Choose **Paste** in the same way, and wait until the copying window is gone.
6. Take out the stick, and switch the car off and on. The normal menu comes back.

`NA.BIN` and `NB.BIN` next to it are spare copies. You don't need them.

## 4. Compare it

Plug the stick into your computer and run this in the folder of the project, with the drive letter of the stick:

```
python cplay/usbware.py D:\NK.BIN
```

It checks that the file is complete, and shows the place, size and checksum of `USBware.dll` and whether the driver knows this version. In another version it also looks for the places that the driver needs.

**Helping with another version.** Save what it prints, and attach that text file to an issue:

```
python cplay/usbware.py D:\NK.BIN > usbware.txt
```

It has addresses and checksums in it, no software and nothing about you or your car.

**Adding another version.** The numbers of the known version are in [`cplay/usbware_id.h`](../cplay/usbware_id.h), and the places that the driver uses are at the top of [`cplay/cplay.c`](../cplay/cplay.c). For another version, `usbware.py` looks for them. Even when it finds them all, the rest of that version has to be compared and tested before anyone installs it. Changing only the checksum makes the driver call the wrong places, which can freeze the unit.

`NK.BIN` is the software of the maker of your unit. Keep it to yourself: do not attach it to an issue or add it to a repository. `usbware.txt` is enough.
