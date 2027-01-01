# VestigiumVersio

*Latin vestigium: footprint, trace.*

A stereo convolution reverb for the Noise Engineering Versio. It plays impulse responses (IRs) of up to 6 seconds, and you can reshape them from the panel: decay, size, bloom, gate and reverse.

**Status:** runs on the Versio. With a 6-second IR, the CPU load is about 67 % at rest and 77 % while the reverb is being rebuilt (measured on Ambient hall).

## Quick start

1. Patch audio into In L and In R, and take Out L and Out R. For a mono source, use In L only: the Versio copies it to In R when nothing is patched there. In stereo, left feeds left and right feeds right.
2. Set **Speed** and **Dense** fully left, **Tone**, **Regen** and **Size** to the middle, the **upper switch** left and the **lower switch** in the middle. The IR now plays as recorded.
3. Turn up **Blend** to about a third.
4. Pick a category with short presses of the FSU button, and an IR within it with **Index**.

To hear a space by itself, turn Blend up and send a trigger to **Gate**.

## Controls

| Control | Left | Middle | Right |
|---|---|---|---|
| **Blend**: dry/wet | Dry only | Equal mix | Reverb only |
| **Speed**: pre-delay | None | 125 ms | 500 ms |
| **Tone**: filter on the reverb | Low-pass, down to 200 Hz | Flat | High-pass, up to 3 kHz |
| **Index**: IR within the category | First IR | | Last IR |
| **Regen**: decay | Much shorter | As recorded | Up to 1.6 times slower |
| **Size**: size of the space | Half | As recorded | Double, 6 s at most |
| **Dense**: bloom, a slow fade-in of the reverb | Off | 0.4 s | 1.5 s |
| **Upper switch**: shape | Natural | Gated | Reverse |
| **Lower switch**: reverb width | Mono | Natural | Wide |

| Button / jack | Function |
|---|---|
| **FSU, short press** | Next category, and back to the first after the last |
| **FSU, held for half a second** | Shows CPU load on the LEDs while held |
| **Gate** | A rising edge sends a click into the reverb. It skips the pre-delay |

### Details

- **Shapes.** *Natural* plays the IR normally. *Gated* holds the reverb up, then cuts it off. *Reverse* plays the IR backwards, so the reverb swells up to a sudden stop.
- **Regen when gated or reversed** sets the length instead: 80 ms–1 s gated, 150 ms–3 s reversed. It can't be longer than the IR itself.
- **Regen to the right** makes the tail fade more slowly, but can't extend it past the end of the stored IR. Size to the right does make it longer, up to 6 s.
- **Size** also shifts the tone, as with a tape at another speed: smaller is brighter, larger is darker.
- **The 6 s limit:** no reverb can be longer than 6 s. Only IRs of up to 3 s can reach double length. Longer ones are still stretched, but fade out at 6 s. An IR that is already 6 s long, like Ambient hall, gets slower and darker but not longer.
- **Speed** bends the pitch of the reverb while you turn it, like tape.
- **Changes to the IR** (Index, Regen, Size, Dense, upper switch, category) are worked out in the background and crossfaded. They start at the front of the reverb and move back through the tail, so a long tail takes a moment to follow.
- **Loudness** is evened out between IRs and settings. The output is limited softly near full level.
- **At power-on** the module starts in the fourth category (Halls). The category isn't saved. Knobs and switches apply as they stand.

## Signal path

The names in italics are the controls on the panel.

```mermaid
flowchart LR
    INL([IN L]) -- dry --> ML((+))
    INL --> PDL[PRE-DELAY<br/><i>Speed</i>] --> XL
    INR(["IN R<br/>(copies IN L if unpatched)"]) --> PDR[PRE-DELAY<br/><i>Speed</i>] --> XR
    INR -- dry --> MR((+))
    BANK[("STEREO IRs<br/><i>FSU: category<br/>Index: IR</i>")] --> SHAPE["RESHAPE IR<br/><i>Upper switch: shape<br/>Regen: decay / length<br/>Size: stretch<br/>Dense: fade-in</i>"]
    GATE([GATE]) -- click --> CONV

    subgraph CONV[CONVOLVER]
        XL(("×"))
        XR(("×"))
    end
    SHAPE -- IR --> CONV

    XL --> TL[FILTER<br/><i>Tone</i>] --> W[WIDTH<br/><i>Lower switch</i>]
    XR --> TR[FILTER<br/><i>Tone</i>] --> W
    W -- wet --> ML -- "<i>Blend</i>" --> LL[SOFT LIMIT] --> OUTL([OUT L])
    W -- wet --> MR -- "<i>Blend</i>" --> LR[SOFT LIMIT] --> OUTR([OUT R])

    classDef box fill:#fff,stroke:#1e1e1e,stroke-width:2px,color:#1e1e1e
    classDef jack fill:#1e1e1e,stroke:#888,color:#fff
    classDef ir fill:#ffb437,stroke:#ffb437,color:#1e1e1e
    class PDL,PDR,XL,XR,TL,TR,W,ML,MR,LL,LR box
    class INL,INR,GATE,OUTL,OUTR jack
    class BANK,SHAPE ir
    style CONV fill:#ffd89b,stroke:#ffd89b,color:#1e1e1e
```

## Which IR is playing?

The **colour** shows the category and the **position** shows the IR. LED 1 normally stays lit in the category colour. When you change IR or category, one LED lights in that colour for about a second: its position from the left is the IR's number. To see it again, turn Index to another IR and back.

The table follows the order you see from power-on: it starts at green, each short press of FSU moves one row down, and after magenta it returns to green.

| Colour | Category | LED 1 | LED 2 | LED 3 | LED 4 |
|---|---|---|---|---|---|
| Green | Halls | Ambient hall (6.0 s) | Bright hall (3.7 s) | Deep listening (6.0 s) | Synth space (6.0 s) |
| Cyan | Plates | Bright plate (2.7 s) | Old plate (1.5 s) | Rich plate (2.7 s) | Warm plate (1.6 s) |
| Blue | Rooms | Acoustic space (1.1 s) | Bright room (1.9 s) | Large chamber (2.2 s) | Warm room (1.6 s) |
| White | Spaces | Church (3.4 s) | Mueller Volksbad (2.8 s) | Sancti Petri Basilica (6.0 s) | – |
| Red | Cabinets | 2x12 Cab and tube | 2x12 Cab | Ragtime studio | – |
| Yellow | Delays | Ambient delay (5.7 s) | Filter ping pong (2.3 s) | Swell (6.0 s) | Synth lead (3.2 s) |
| Magenta | Effects | Metal ring (3.1 s) | Space voice (1.9 s) | Sweep (1.8 s) | The Tomb (2.9 s) |

The times are the stored lengths. The cabinets are under 0.1 s. Index is split evenly between the IRs in the category, so with four IRs each has a quarter of the travel.

This table matches the supplied `IRs/` folder. It changes if you add, remove or rename files.

## LEDs

| LED | Normally shows |
|---|---|
| 1 | Category colour |
| 2 | Blue while the IR is being rebuilt, otherwise off |
| 3 | Input level |
| 4 | Output level |

- **Levels:** green is signal, yellow is healthy, red is close to full level, white is full level or above. On the output, limiting starts at red.
- **While holding FSU:** each lit LED is another 25 % of CPU load. If they are magenta, the CPU was overloaded and the firmware has shortened the longest tails until the next restart.
- **All red at start-up:** the IR data is damaged. Flash again.

## Starting points

Settings not mentioned stay as in the quick start.

- **Real room behind a dry sound:** Rooms, Blend a quarter to a third, a little Speed to keep the attack clear.
- **Gated drums:** Plates or Rooms, upper switch in the middle, Regen around the middle for about 0.3 s.
- **Reverse swell:** Halls, upper switch right, Blend high. Regen sets how long the swell takes.
- **Pad from anything:** Halls, Blend fully right, Dense past the middle, Size right.
- **Speaker cabinet:** Cabinets, Blend fully right, so none of the direct sound passes. Lower switch left for mono.

## Installing

The firmware runs from the Daisy Seed's QSPI flash and needs the Daisy bootloader, like ChambersVersio. If ChambersVersio is on the module now, skip step 1.

1. **Once per module:** hold BOOT, press RESET, release BOOT. Run `make program-boot`.
2. Type `make program-dfu` without pressing Enter. Press RESET (without BOOT), then press Enter within 2 seconds.

The image is almost 8 MB because the IRs are in it, so flashing takes far longer than for the other firmwares. It replaces ChambersVersio in QSPI. Installing a stock Noise Engineering firmware overwrites the bootloader, so repeat step 1 afterwards.

**Updating only the code:** when the IRs haven't changed since the last `make program-dfu`, run `make program-code`. When it says it's waiting, press RESET (without BOOT). It takes about 15 seconds.

If flashing is interrupted, nothing is damaged: flash again. If the module doesn't respond to RESET any more, start from step 1.

## Using your own IRs

Put WAV files in `IRs/<Category>/` and run `make`. The converter needs Python with numpy and scipy.

- Mono or stereo; 16, 24 or 32-bit; any sample rate. Stereo files are used as left-to-left and right-to-right.
- Categories and files are sorted alphabetically. Up to 7 categories get their own colour, and up to 4 IRs per category their own LED position. More work, but share them.
- All IRs together must fit in about 7.3 MB. Tails are trimmed at the same level everywhere until they do, so fewer IRs means longer tails. The build prints the level and every length.
- The first 85 ms (or all of an IR up to 0.5 s) is stored as 16-bit, the rest as 8-bit with a scale factor per 32 samples.

## Building from a fresh clone

```sh
git submodule update --init --recursive
(cd libDaisy && make) && (cd DaisySP && make)
make
```

The WAV files are not in this repository. Put your own in `IRs/<Category>/` first, see "Using your own IRs".

## Tests

On the PC, with MSYS2's MinGW64 compiler:

```sh
python tests/run_tests.py    # engine against numpy and the original WAVs
```

`tests/firmware_cli.cpp` runs the complete firmware with a simulated panel. It uses the libDaisy stand-in in `../VersioRack`. In Git Bash:

```sh
PATH=/c/msys64/mingw64/bin:$PATH g++ -std=c++17 -O2 -Wall -static -I../VersioRack/shim -I../VersioRack/src tests/firmware_cli.cpp ../VersioRack/src/emu_runtime.cpp -o build/firmware_cli.exe
./build/firmware_cli.exe panel & ./build/firmware_cli.exe stress & wait
```

To play it in VCV Rack, use the VestigiumVersio module in [VersioRack](../VersioRack/README.md), with Rack at 48 kHz. After changing `IRs/`, run `make` here before rebuilding the plugin.

## License

MIT for the code, see [LICENSE](LICENSE). The IRs have their own terms: check them before sharing the WAVs, `ir_bank.bin` or a built firmware.
