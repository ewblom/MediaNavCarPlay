# How it works

CarPlay is a session between an iPhone and a car. The iPhone draws the screen, sends it as video, and does all the thinking. The head unit shows the picture, plays the sound, and sends back touches, buttons and the microphone. This page follows that from the USB cable to the screen and the speakers.

## The whole system

```mermaid
flowchart LR
    iPhone <-->|USB cable| USB[USB chip]
    subgraph unit [Head unit]
        USB <--> D["cplay.dll<br/>our driver"]
        D <--> P["cplive.exe<br/>our program"]
        P <-->|I2C| C[Apple sign-in chip]
        P --> L[Display]
        P <--> A[Speakers and microphone]
        T[Touch screen] --> P
        P <-.->|passes on what is not for CarPlay| M[Menu of the car]
        W[Steering wheel buttons] --> P
    end
```

- **`cplay.dll`** borrows the USB chip from the software of the unit while the socket is empty or an iPhone is in it, and hands the iPhone's data to our program. For anything else, such as a USB stick, the unit gets the chip back at once.
- **`cplive.exe`** does everything else: network, encryption, picture, sound, touch and buttons.
- **The sign-in chip** is the one the factory built in for iPod support. It proves to the iPhone that it talks to a real accessory. Its secret never leaves the chip.

Nothing of the factory software is changed. The menu of the car keeps running next to CarPlay.

## From plugging in to a picture

```mermaid
sequenceDiagram
    participant i as iPhone
    participant u as Head unit
    participant c as Sign-in chip
    u->>i: Switch to CarPlay mode (USB)
    u->>i: Pair, and open an encrypted connection
    Note over i: First time: "Trust this computer?"
    i->>u: Prove that you are an accessory
    u->>c: Sign this
    c-->>u: Signature
    u-->>i: Certificate and signature
    i->>u: CarPlay is available
    u->>i: Start it, here is my network address
    Note over i,u: From here on: a network (IPv6) over the same cable
    i->>u: Pair again, now for the session itself
    i->>u: What can you do?
    u-->>i: 640x384, 20 pictures a second, touch, sound, microphone
    i->>u: Picture and sound
```

The keys of both pairings are kept, so later connections need no questions.

**iPhone plugged in before the car starts.** The unit's own iPod driver is ready first and takes the iPhone. The USB code offers a device to other drivers only when it is plugged in, so our driver takes it over once, right after it starts. For the iPhone and the iPod driver that looks like unplugging and plugging in again.

## When the connection fails

CarPlay repairs its own connection. The cable stays in.

| What goes wrong | What happens |
|---|---|
| One byte arrives damaged over USB | It is found with the check of the message, and repaired |
| The iPhone breaks off, or does not answer | New connections over the same link, for up to 30 seconds |
| That does not help, or CarPlay ends although the cable is in | The driver lets the iPhone go and takes it again, like unplugging and plugging in. At most 3 times in a row |
| The iPhone does not switch to CarPlay mode | It is asked again, 3 times. After that the unit uses it as an iPod |
| The iPhone is locked, or waits for "Trust" | The menu of the car comes back after about half a minute. CarPlay opens as soon as the iPhone goes on |
| Another iPhone, or a pairing that no longer works | It pairs again |
| The program hangs | It is ended after a minute without a sign of life, and starts again |
| Nothing helps within about 2 minutes | A message for 6 seconds, then the menu of the car. The next plug-in starts from the beginning |

After a refused "Trust" it does not ask again until the next plug-in.

## Picture

```mermaid
flowchart LR
    N["Network thread<br/>decrypt"] --> Q[Queue]
    Q --> H["Decoder thread<br/>reads the H.264 data"]
    H -->|blocks from earlier pictures| M["Video chip, part 1<br/>draws them"]
    M --> F["Decoder thread<br/>adds the rest"]
    F --> K["Video chip, part 2<br/>to screen colours and size"]
    K --> V["Display layer<br/>two pictures in turn"]
    V --> S[Screen]
    F -.->|no chip, or something covers CarPlay| G["Processor makes the colours<br/>and draws in the window"]
    G -.-> S
```

1. **Receive.** The iPhone sends H.264 video over TCP, encrypted with ChaCha20-Poly1305.
2. **Decode.** The processor and the video chip share this. Most of a picture consists of blocks that moved a little since an earlier one. The chip draws those, while the processor already reads the next picture. Afterwards the processor adds what the chip cannot do, such as new blocks and the finer details. This is the most expensive step: about 19 ms of processor time for each picture, and about 26 ms without the chip. That is why the unit asks for 640x384 and not for the 800x480 of the screen.
3. **Colours.** Video stores brightness and colour separately, the screen wants red, green and blue. Another part of the video chip converts them, and enlarges the picture to the whole screen, while the processor decodes the next one. Before each session one test picture goes through the chip. If the result is wrong or late, the processor does this step, and the unit asks for 800x480.
4. **Show.** The result lies in a layer of the display chip, so nothing is copied to the screen. There are two pictures: one is shown while the other is filled.

**Keeping the delay short.** A picture that waits is a picture that comes late. So the unit accepts new video only while fewer than two pictures wait. The iPhone notices that and leaves pictures out by itself. That is also why 20 pictures a second feels better than 30: the processor can keep up.

**What covers CarPlay.** A display layer lies over every window. When the volume or another window of the car appears, the layer goes off and the picture is drawn in a normal window, below it. The reversing camera always comes first: nothing is drawn while it is on.

**When the chip fails.** The processor can do everything itself. Some pictures of the chip are checked. When it is late or draws something wrong, the processor makes that picture, and after repeated problems it goes on without the chip. Once a reversing camera was seen, the chip is left alone.

## Sound

```mermaid
flowchart LR
    I[iPhone] -->|"music, calls, Siri"| R1[Ring buffer 1]
    I -->|"directions, short sounds"| R2[Ring buffer 2]
    R1 --> T[Sound thread]
    R2 --> T
    T --> D[Sound driver mixes both] --> X[Speaker switch] --> S[Speakers]
    MIC[Microphone] --> ST[Sound thread] --> E[Encrypt] -->|calls and Siri| I2[iPhone]
```

- **Quality.** The iPhone sends plain 16-bit samples, so nothing is lost by compressing and nothing has to be decoded.
- **No gaps.** Sound arrives over UDP, a little irregularly. The ring buffers smooth that out, and the sound thread goes before the picture. A late picture is hardly noticed, a gap in the music is.
- **Staying together.** The clocks of the iPhone and the unit never run at exactly the same speed. The program tells the iPhone how far the speakers really are, and leaves out or repeats a single sample when needed.
- **Speaker switch.** The unit chooses between radio, USB and Bluetooth. While CarPlay plays, the program asks for the USB source, and afterwards for the one that was there before.
- **Microphone.** Only open during a call or while Siri listens. It gets quieter while the other person talks, against echo.

## Threads

| Thread | Work |
|---|---|
| Sound | Fills the speakers, reads the microphone. Goes first |
| Network | USB, decryption, messages, touches |
| Decoder | Decodes and draws |
| Chip | Waits while the video chip draws blocks |
| Colours | Waits while the video chip makes the colours |
| Window | Touch screen, camera, switching to the menu of the car |
| Buttons | Steering wheel |

The navigation of the car is told to step back while CarPlay is on the screen, so that it cannot slow down the picture.

## Touch and buttons

- **Touch** goes to the iPhone as if a touch screen were connected to it.
- **Steering wheel buttons** first come to our program. Next, previous, voice and phone go to CarPlay while it is active. **Mode** turns to the next page of the home screen while CarPlay is on the screen, and leads home from an app or from the last page: the program finds the row of page dots in the picture, then makes the swipe or the tap itself. Everything else goes on to the menu of the car.
- **Switching.** The car icon in CarPlay opens the menu of the car. A CarPlay button on the home screen leads back. The program recognises that screen by the colours of its tiles. A call or the voice button brings CarPlay to the front.

## Starting and installing

The unit starts our program by itself. No factory file is changed for that, because its own start program already looks for extra programs in two fixed places:

| When | What the unit looks for | What we put there |
|---|---|---|
| A USB stick is plugged in | `ULC2_recovery.exe` on the stick | `cplive.exe` under that name: the window with Install and Uninstall |
| Every start of the unit | `\Storage Card3\DevHealth60.exe` | The same program, put there by Install: CarPlay itself |

Neither file exists on a normal unit or stick. The unit only checks the name, and runs whatever program has it.

```mermaid
flowchart TD
    S[USB stick plugged in] --> L{"ULC2_recovery.exe<br/>on the stick?"}
    L -->|yes| B["Our window over the menu<br/>Install, Uninstall, Close"]
    B -->|Install| C["Check the hardware,<br/>make keys, copy, read back"] --> R["CarPlay runs,<br/>and starts with the unit"]
    B -->|Uninstall| X[Delete exactly what was added]
```

**One program, two jobs.** `cplive.exe` looks at its own name. As `ULC2_recovery.exe` it shows the window, as `DevHealth60.exe` it runs CarPlay.

**Why the window appears over the menu.** The menu of the car is an ordinary Windows CE program with one window as large as the screen. Any other program may open a window too. Ours is small and marked "topmost", so Windows keeps it above the menu. The menu runs on underneath, and is back as soon as the window closes. While the reversing camera is on, our window hides.

**CarPlay itself is not topmost.** It fills the screen, so it would cover the camera and the volume. It is a normal window that comes to the front when needed.

**What Install does.** It first asks the driver whether it knows this version of the unit's software, and stops if not. Then it makes keys if the unit has none yet, puts them and the driver in `\Storage Card3\CarPlay`, reads them back, and puts the program in place last. So the unit never finds half an installation. Uninstall deletes exactly what was added.

**Emergency brake.** If the program fails three times in a row while starting, it does nothing at the next start. So there is always a start in which it can be removed.

## Keys

| File | What it is | Where it comes from |
|---|---|---|
| `identity.bin` | Who the unit is for the iPhone: random keys and names | Made by the unit itself during the first Install |
| `pairing.bin` | That this iPhone trusts this unit | Made when you tap "Trust" on the iPhone |
| `airplay.bin` | The same for the CarPlay session | Made at the first session |

Everybody gets an `identity.bin` of their own, made automatically. With one shared file, anyone who has it could pose as the computer your iPhone trusts. The random numbers for it come from Windows, mixed with the exact moments of your touches. If Windows gives none, Install stops.

All three are private. The signature that proves "this is a real accessory" is made by the sign-in chip, each time anew.

## Where to look in the code

| Part | Files |
|---|---|
| USB driver | [`cplay/cplay.c`](../cplay/cplay.c) |
| First pairing and sign-in | [`cpauth/identity.c`](../cpauth/identity.c), [`lock.c`](../cpauth/lock.c), [`iap.c`](../cpauth/iap.c), [`chip.c`](../cpauth/chip.c) |
| Network | [`cpsess/net.c`](../cpsess/net.c) |
| Session and messages | [`cpsess/air.c`](../cpsess/air.c) |
| Picture | [`cpsess/live.c`](../cpsess/live.c), [`convert.c`](../cpsess/convert.c), [`layer.c`](../cpsess/layer.c) |
| Sound and microphone | [`cpsess/sound.c`](../cpsess/sound.c), [`mic.c`](../cpsess/mic.c) |
| Installer | [`cpsess/install.c`](../cpsess/install.c), [`make_stick.py`](../make_stick.py) |
