# Getting NK.BIN from your head unit

**You do not need this to install CarPlay.** It is for finding out why a unit is not supported, for debugging, and for adding support for another version.

The driver calls the USB software of the unit, `USBware.dll`, at fixed places, so it works with one version of it. That file is part of Windows CE and cannot be copied by itself, but it is inside `NK.BIN`, the system image that every unit keeps as a normal file.

You need a USB stick (FAT32 or exFAT) and about 10 minutes. Stay parked, with the ignition on.

> [!CAUTION]
> Only **copy** `NK.BIN`. Never move, rename, change or delete anything on the unit: it may not start again.

```mermaid
flowchart LR
    A["Settings<br/>System<br/>System version"] --> B["Touch the<br/>5 places"]
    B --> C["Code 0362<br/>OK"]
    C --> D["Code 6971<br/>OK"]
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

| Step | Type | Then | What it does |
|---|---|---|---|
| 1 | `0362` | OK | Turns test mode on |
| 2 | | Delete the four digits | |
| 3 | `6971` | OK | Closes the menu and opens the Windows desktop |

`0362` is a switch: the second time it turns test mode **off** again. If `6971` does nothing, enter `0362` once more and then `6971`. Do not try other codes, because some of them change settings.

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

It checks that the file is complete, and shows the place, size and checksum of `USBware.dll` and whether the driver knows this version.

**Adding another version.** The numbers of the known version are in [`cplay/usbware_id.h`](../cplay/usbware_id.h), and the places that the driver uses are at the top of [`cplay/cplay.c`](../cplay/cplay.c). For another version, all of those have to be found again. Changing only the checksum makes the driver call the wrong places, which can freeze the unit.

`NK.BIN` is the software of the maker of your unit. Keep it to yourself: do not share it or add it to a repository. When you report a version, the lines that `usbware.py` prints are enough.
