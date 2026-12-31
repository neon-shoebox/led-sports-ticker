# Ticker firmware for the MatrixPortal S3

Runs the same scores, layouts and web page as the emulator. Version 0.8.0. Running on a real board with one
64x64 panel. Two panels and the housing buttons have not been confirmed on hardware yet.

## Before you power it

1. Unplug everything. For 64x64 panels, look at the "Address E" jumper on the back of the MatrixPortal. Adafruit sets it to "8", which suits their
   panels. Change it only if the panel's own instructions say "16", or if the picture shows doubled or mixed-up rows.
2. Push the board onto the panel's INPUT connector.
3. Two panels: run a ribbon cable from the first panel's OUTPUT to the second's INPUT, and power both panels from a separate
   5V supply (10A is comfortable; each panel can draw up to 4A), not from the MatrixPortal's screw terminals. The MatrixPortal then runs from its
   own USB-C cable, or from a 5V-to-USB-C lead on the same supply. With two supplies, connect their grounds together. Don't feed power into the
   MatrixPortal's screw terminals: they are outputs, and plugging in USB as well could damage something.

## Install over USB (once per board)

1. Connect the board to your computer with a USB-C data cable.
2. Double-press the Reset button. A drive called MATRXS3BOOT appears. If it doesn't, try again a little faster or slower.
   Some boards ship without this feature: https://learn.adafruit.com/adafruit-matrixportal-s3/factory-reset shows how to add it.
3. Copy `release/ticker-0.8.0-install.uf2` to that drive. It disconnects by itself, and the ticker starts.

This replaces what was on the board, including any files on a CIRCUITPY drive.

## Connect it to WiFi

1. The panel shows a network name, like Ticker-A1B2, and a password. Join it from your phone. If the picture is unreadable, press the Up button to
   try the next panel size (64x32, 64x64, 128x64, 64x128). The name and password are also printed over USB serial at 115200 baud.
2. The setup page should open by itself. If not, open http://192.168.4.1
3. Pick your home WiFi (2.4 GHz only) and enter its password. The panel then shows the ticker's address.

Open that address, or http://ticker.local, for the same settings page the emulator has. With two tickers, set up one at a time and give each its own
name under Network.

## Update over WiFi

Settings page, This ticker, Install update, then choose the file ending in `update.bin`. Settings and clips are kept. Wrong or damaged files are
refused, and an update that keeps crashing at startup is undone after three tries. The USB steps above always work as a fallback.

## Buttons

| Button | Does |
|---|---|
| Up | Next page. Hold: show the address. During WiFi setup: next panel size |
| Down | Previous page |
| Both for 5 seconds | Forget the WiFi and start setup again |

### Adding your own buttons

Three optional buttons, for example on the housing. Use any momentary push button that is normally open. Unplug the board first. Wire one leg of each
button to its pin and the other leg to GND (all three can share one GND wire). No resistors are needed. Never connect a button to 5V, 3.3V or VIN.

| Button | Pin on the MatrixPortal | Does |
|---|---|---|
| Previous | TX | Previous page |
| Hold | RX | Stay on this page. Press again to move on |
| Next | A4 | Next page. Hold down: show the address |

Pressing Previous and Next together for 10 seconds forgets the WiFi, the same as Up and Down. You can leave out any button you don't want.
While a page is held, a small red square flashes slowly in the top right corner. Scores and clocks keep updating. If the game drops off the list, the
display is changed, or the board restarts, the ticker goes back to changing pages. Pins A1 to A3 are left free for a line-in audio board.

## If something looks wrong

Blank, scrambled or flickering: settings page, This ticker, Panel type and Shift timing. Swapped colors: Color order. Second panel in the wrong
place or upside down: the two-panel switches there.

Dead pixels: settings page, This ticker, LED test fills the panel with red, green, blue, then white for 5 seconds each. It never goes above 20%
brightness. Next and Previous change the color.

White looks blue or green: settings page, This ticker, White balance. Leave the weakest color at 100% and lower the others. Panels differ, so set
each ticker by eye. Gamma, below it, sets how dark the dim colors are: 1.0 leaves them alone.

Picture one pixel to the left: turn Shift timing on. Adafruit's 64x64 panel (3649) needs it, so it is on by default from version 0.2.1. A ticker
updated from an earlier version keeps the setting it had.

"Can't reach the ticker" in Now Playing Recorder although songs show up: update the board to 0.2.2 or later.

Visualizer empty: settings page, Music, Now Playing Recorder says whether live audio is arriving. It sends to one address at a time, so it must be
this ticker's address and not `localhost:8064`, which is the Mac app. If the song shows but no audio arrives, turn Send to Ticker off and on.

## Good to know

- There is no password on the settings page. Anyone on your WiFi can change settings and install updates, so don't open it to the internet.
- The WiFi password is stored unencrypted on the board. Use "Change WiFi" before giving a board away.
- Now Playing Recorder: set its LED Ticker address to `ticker.local` (or the name you chose).

## Build it yourself

    pip install platformio
    cd firmware && pio run

New files land in `release/`. `pio run -e emulated` builds a version for Espressif's QEMU, using their network driver in `emulated/` (Apache 2.0).
The panel driver is [ESP32-HUB75-MatrixPanel-DMA](https://github.com/mrcodetastic/ESP32-HUB75-MatrixPanel-DMA) (MIT).
