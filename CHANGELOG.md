# Changelog

## 1.0.1 (2027-01-02)

CarPlay repairs its own connection. Unplugging and plugging in again should rarely be needed.

### Connection

- **Damaged data is repaired.** The USB software of the unit sometimes damages one byte. In an encrypted message that ended the connection. Now the byte is found and repaired, and what the unit sends is laid out so that it has no weak byte.
- **It tries again by itself.** When the iPhone breaks off or does not answer, CarPlay makes new connections over the same link for up to 30 seconds.
- **It replugs by software.** If that does not help, or CarPlay ends while the cable is still in, the driver lets the iPhone go and takes it again. At most 3 times in a row.
- **It asks again for the CarPlay mode** when the iPhone does not switch to it.
- **A second iPhone** that already knows the unit is paired again. Before, it was refused every time.

### No more waiting at "Connecting"

- Shorter limits for every step, based on times measured in the car.
- After about 2 minutes without success it makes no new attempts. You see a short message, and the menu of the car comes back.
- When the iPhone is locked or waits for "Trust", the menu of the car comes back after 30 to 45 seconds. CarPlay opens as soon as the iPhone goes on.
- A program that hangs while connecting starts again after 1 minute instead of 8.

### Reports

- The report of the last failed start is kept on the unit. The install window copies it to the USB stick.

### Updating

Put the new files on the stick and tap **Install**. Your keys and pairing stay. The driver `cplay.dll` is new as well, so copy the whole zip and not only the program.

## 1.0.0 (2026-12-30)

First release.

- Wired CarPlay with picture and touch, at 20 pictures a second
- Music, directions, phone calls and Siri, through the speakers and the microphone of the car
- Buttons on the steering wheel, with **Mode** for the next page or the home screen of CarPlay
- A CarPlay button in the menu of the car
- Install and Uninstall from a USB stick
