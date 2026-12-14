# Tab5 keyboard strap

A printed bar that screws across the back of the deck and ties the Tab5 to
the Tab5 Keyboard, so the joint between them stops flexing. Nothing is added
to the front.

![The strap on the plate](tab5_strap.png)

The bar lies across the keyboard's back just below the seam and screws into
the keyboard's two brass inserts. Three tabs reach up over the seam into the
Tab5's bottom row of brass inserts: both corners and the middle one. Shallow
pockets on the side that touches the deck clear the keyboard's two corner
screws and the two small screws on the Tab5's rim. The bar runs under the
ExtPort header pins and stops short of the NP-F battery.

| | |
|---|---|
| Size | 127 x 23 x 4.5 mm, one part, about 7 g |
| Screws | 5 x M3x8, button or socket head |
| Material | ASA (PETG works; PLA softens in a hot car) |

## Files

| File | What it is |
|---|---|
| `tab5_strap_X1C_ASA.3mf` | Ready to print: Bambu Lab X1 Carbon 0.4, Bambu ASA, 0.20 mm Strength (6 walls), Textured PEI, sliced (about 15 min) |
| `tab5_strap.stl` | The part alone, already oriented for printing, for any slicer |
| `tab5_strap.py` | The parametric source: regenerates the STL |

## Print

- Flat, outer face down, as the STL comes. The pockets then face up and need
  no bridging, and the face you see on the deck gets the bed's finish.
- 0.2 mm layers, 6 walls or 100 % infill, no supports.
- ASA: 260-270 °C, bed 100 °C, enclosure closed, brim on (Bambu's auto brim
  adds one for ASA). Let it cool in the closed printer or the ends may curl.
- On another printer or plate, open the STL and pick your own ASA profile.

## Fit

1. Lay the bar on the back, pockets against the deck.
2. Start the middle Tab5 screw, then the two corner Tab5 screws, then the two
   keyboard screws.
3. Tighten everything once the bar lies flat. Snug is enough: these are brass
   inserts in plastic.

The middle Tab5 hole is round and locates the bar. The corner Tab5 holes are
slotted 0.8 mm each way along the bar to take up ASA shrinkage, and the
keyboard holes are slotted 1.2 mm each way up and down.

## Where the numbers come from

The Tab5 insert positions come from M5Stack's Tab5 model
([M5_Hardware](https://github.com/m5stack/M5_Hardware), MIT). The keyboard
inserts and the case screws were measured from a photo of a deck's back,
scaled from the Tab5 inserts (about 0.5 mm). Assumed, not measured: the
keyboard inserts take M3, and the two backs are level across the seam.

## Regenerate

```sh
pip install manifold3d numpy
python3 tab5_strap.py            # writes tab5_strap.stl
```

Every dimension is a named constant at the top of `tab5_strap.py`. The script
refuses to write a part that overlaps the ExtPort header, the battery or the
LoRa module.
