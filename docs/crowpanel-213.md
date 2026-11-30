# CrowPanel 2.13" panel notes

What the 2.13" board turned out to be, from probing it, timing its refreshes and Elecrow's
current demo code (`example/arduino-v1.2` in their 2.13" repository). Elecrow's wiki names two
controllers for it, SSD1680Z and JD79661, and the JD79661 datasheet they ship describes a colour
part with other commands, so most of this was found on the board rather than read.

- **Which board.** The version is printed on the back, under the SKU. This is V1.2, which
  `crowpanel_213_v1_2` drives; Elecrow's current code for it (`arduino-v1.2`) drives this
  controller, and their older examples an SSD1680, which this driver does not.
- **Which controller.** Not an SSD1680: BUSY idles high and falls while the controller works,
  and the SSD1680's reads (0x2F, 0x2E) return nothing, while the UC-style ones answer: 0x70 gives
  `00 0A FF FF FF 0A 0F` and 0x71 0x13 when idle. Elecrow calls it JD79661. It behaves as a black
  and white member of the 4.2"'s UC8276C family: the same setup commands, the same five waveform
  registers, the same 0x30 frame rates and 0x40 temperature read.
- **Pins.** SPI clock GPIO12, data GPIO11, CS 14, DC 13, reset 10, BUSY 9, panel power GPIO7.
  The controls are the other boards': dial up GPIO6, dial down GPIO4, dial press GPIO5, MENU
  GPIO2, EXIT GPIO1.
- **The RAM is 128 by 250; the glass shows 122 by 250.** Its rows are 128 pixels (0x61 `80 00
  FA`), and the glass shows the first 122: a block on the last 8 columns showed 2 pixels wide.
  The driver keeps 128 and draws within 122.
- **Upright, the other way from Elecrow.** Elecrow's panel setting (0x00 `F7 8A`) scans the gates
  in the direction that, with ESPHome's rows and columns, mirrors every picture; no rotation can
  undo a mirror. The driver sets the other direction (0x00 `FF 8A`), which leaves the panel
  upright in portrait with the USB-C port on the right.
- **The waveform format.** A table is seven groups of eight bytes: a repeat count; the levels of
  phases A to D, two bits each from the top (0 V, 01 VSH drives black, 10 VSL white); A's frames,
  B's frames and their repeat; C's frames, D's frames and theirs. Frames are a whole byte. The
  registers are the 4.2"'s: 0x20 VCOM, 0x21 WW, 0x22 black to white, 0x23 white to black,
  0x24 BB. Decoded by timing refreshes that drive nothing: 32 frames of C or D added 471 ms at
  67.8 Hz; A's and B's frames counted only with their repeat byte set, a repeat of 11 running
  past 6 s; the group's own repeat doubled the lot; and a refresh lasts as long as its longest
  table, VCOM included. The driver keeps the 4.2"'s seven-byte groups, levels in each phase's top
  bits, and repacks them as they load.
- **A refresh with nothing loaded never finishes.** With the registers as a reset leaves them,
  0x17 `A5` held BUSY low past 6 s, until another reset. Every refresh here loads its own
  waveform first.
- **The banks swap with every refresh.** The controller reads its two RAM banks the other way
  round, 0x10 as new and 0x13 as old, on every second refresh after a hardware reset. Four-grey
  refreshes one after another came out right, then with dark and light swapped (0.77 and 0.42
  where 0.42 and 0.77 belonged), then right again. One-way pushes on thirds of a white panel
  went black on the first and third refresh after a reset and stayed white on the second. A
  hardware reset starts the count again. Elecrow's code swaps the 0x22 and 0x23 tables every
  refresh; the driver does too, counting from each reset, which leaves the planes meaning what
  they always mean.
- **Picking a table.** As on the 4.2": each pixel's NEW bit (0x13) and OLD bit (0x10), 1 white,
  pick WW, black to white, white to black or BB, with the bank swap allowed for.
- **Frame rates.** 0x30 as on the 4.2": 5 Hz steps from 5 Hz at 0x00 to 120 Hz at 0x17, then
  10 Hz steps to 200 Hz at 0x1F; bit 5 is ignored except at 0x20. This controller's clock runs
  about 2.5% slow: 0x09 measured 48.8 Hz, 0x0D 67.8, 0x17 116.7 and 0x1F 195.
- **The panel's temperature.** 0x40 after the supplies come on reads it, through the same 3-wire
  read as the 4.2"; before then it reads 0xDA. It read 17 and 18 °C at the bench.
- **The supplies.** Switching them on takes 41 ms and off 30 ms.
- **The power switch cuts the ground.** GPIO7 switches the panel's ground, not its supply, so
  with it off, any line to the panel held low hands the controller a ground back through its
  inputs' protection diodes and keeps it running.
- **A wedged controller, and getting it back.** Now and then, after the ESP was reflashed, the
  controller held BUSY low through every hardware reset; it came about one flash in five when
  reflashing just after a deep sleep and wake, and never in 14 tries of resets and flashes part
  way through refreshes. Switching the power off did not clear it while the lines to the panel
  were held low, not even for 30 s; with every line floating, 2 s did. So after a reset at boot,
  or when its watchdog gives up on an update, the driver checks BUSY, and a controller still busy
  gets 2 s without power with every line to it floating, the SPI bus's taken from the peripheral
  and handed back after, then another reset. On a wedged panel that brought it back each time.
- **Voltages.** Elecrow's: power setting 0x01 `03 00 3F 3F 03`, booster 0x06 `27 27 2F`.
- **VCOM belongs at -1.1 V, not Elecrow's -0.8 V.** VCOM_DC (0x82, -0.1 V a step from -0.1 V) is
  where a frame at 0 V leaves a pixel as it is, and scans and ticks hold every pixel they do not
  push at 0 V. Over seven grey bands, 1600 frames driving nothing at 100 Hz: at -1.1 V black's
  reflectance against white's stayed at 0.122 and the greys moved by 0.02 at most; at -0.8 V
  black went from 0.120 to 0.127; at -0.3 V black lightened, to 0.150; and at -1.9 V white
  darkened until the greys read up to 0.16 lighter. Everything below was measured at -1.1 V.

## Measured

At 17 and 18 °C, on the driver as it is:

- **Full refreshes:** black and white 0.91 to 0.94 s, four greys about 3.0 s, seven greys 3.1 s.
- **Fast partials:** 0.41 to 0.46 s. The balanced partial after a wake: 0.96 s.
- **Glides:** about 0.46 s for a count, 1.9 s for the whole panel at once.
- **Live mode:** about 22 ticks a second.
- **Deep sleep:** the glided pixels were settled before sleeping (743 of them, in one cancelling
  refresh) and the board woke and drew its first partial.

## In perceptual lightness

Measured as on the other boards (docs/crowpanel-579.md, "Measuring greys"): four exposures, the
camera's inverse response fitted jointly with each patch's light, CIE L* between black and white.
For the glide grid each patch is first divided by a flat white frame's light at the same place,
since the light on the bench is not even.

- **Four greys** read 0.30 and 0.66. The 4.2"'s tables landed them at 0.39 and 0.77, so this
  panel's end a frame darker: dark grey a frame of black more, light grey a frame of black before
  its last white, each paid back in group 0.
- **Seven greys** read 0.00, 0.11, 0.32, 0.48, 0.70, 0.83 and 1.00. This ink barely moves for
  short frames and then all at once: the half steps (3, 5 and 4 frames) moved nothing at 200 Hz,
  overshot almost to white at 70 Hz, and at 170 Hz 2, 4 and 3 frames land the seven as above.
  They are capped at 170 Hz in the warm, where the 4.2"'s go to 200.
- **Fast partials** push 15 frames: white to black fully, black to 0.95 of white, where a grey
  refresh's own white over a black it had just cleared read 0.96. 12 frames reached 0.93.
- **Glides** run at 170 Hz. From a white settled by the black and white refresh, binary-digit
  scans of black reached 0.91, 0.68, 0.53, 0.40, 0.22, 0.10 and 0.03 after 2, 4, 6, 8, 12, 16 and
  20 frames, and went past black, to -0.12 at 64; white from black stopped at 0.88. Pixels fresh
  from a grey refresh move far less for black than that: a table read off these curves glided
  up to 0.38 light. Tuned instead on a 7x7 grid of every level to every other against an exact
  refresh of the same grid, one round of corrections, each glide by its error over its measured
  slope, brought every glide within 0.02, 0.007 out on average; the next round stayed within
  the measurement's 0.01. Glides to white reach a refreshed white.
- **Ticks** are 4 frames at 170 Hz. From a grey refresh's white they left 0.85, 0.56, 0.38,
  0.28, 0.19, 0.15, 0.08, 0.02, -0.01 and -0.04 after 4, 8, 12, 16, 20, 24, 32, 40, 48 and 64
  frames; from its black 0.15, 0.52, 0.74, 0.81, 0.85, 0.88, 0.90, 0.91, 0.90 and 0.90. A pixel
  ticked to white lands at about 0.90 until a grey refresh settles it. After 40 s of the live
  demo's ball, a grey refresh left no trace of its path.

## Still open

- **Grey partials.** The 4.2"'s controller refreshes a partial window (0x90 to 0x92); this one
  may too, but it is untried, so grey partials are not offered and a glide's drive settles at
  the next full grey refresh.
- **Turbo** is not offered on this board.
- **Temperature.** The frame rates follow the 5.79" panel's maker's curve, as on the 4.2", and
  everything here was tuned at 17 and 18 °C only.
