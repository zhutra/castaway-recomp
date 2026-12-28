# Controller style

The game shows buttons in two ways:

## 1. Pictures (nearly everything)

The disc also holds the button pictures of the Xbox version, which this game never used. The first
start copies them from the player's own disc (`castaway/buttons.py`). The setting "Controller style"
draws them in place of the PlayStation ones while the game runs.

No picture from the game may be included in the release.

| PlayStation 2 | Button on an Xbox | Size | Shown with "Xbox" |
|---|---|---|---|
| Cross | A | 32x32 | from the disc (`button_xbx_a`) |
| Circle | B | 32x32 | from the disc (`button_xbx_b`) |
| Square | X | 32x32 | from the disc (`button_xbx_x`) |
| Triangle | Y | 32x32 | from the disc (`button_xbx_y`) |
| D-pad | D-pad | 32x32 | from the disc (`cntr_XBX_Dpad`) |
| D-pad, one direction | D-pad, one direction | 32x32 | from the disc (`cntr_XBX_DupB`, `DdwB`, `DlfB`, `DrtB`) |
| Left stick | Left stick | 32x32 | from the disc (`cntr_XBX_Lanl`) |
| Right stick | Right stick | 32x32 | from the disc (`cntr_XBX_Ranl`) |
| Start | Menu | 64x64 | from the disc (`cntr_XBX_strt`, 32x32, enlarged) |
| Select | View | 64x64 | from the disc (`cntr_XBX_back`, 32x32, enlarged) |
| L1 | LB | 32x32 | our own picture, `castaway/buttons/LB.png` |
| R1 | RB | 32x32 | our own picture, `castaway/buttons/RB.png` |
| L2 | LT | 32x32 | our own picture, `castaway/buttons/LT.png` |
| R2 | RT | 32x32 | our own picture, `castaway/buttons/RT.png` |

"Controller style" only changes the pictures. "Button layout" changes what the buttons do. "Auto" goes by
the controller used last: Xbox for an Xbox controller, PlayStation for any other or for none.

The game goes back with Triangle and opens the inventory with Circle. With the button layout "Xbox",
B (or Circle) goes back instead, so the pictures of these two buttons change places, in both styles.

Our own pictures are stored upside down and at half opacity, because that is how the PS2 keeps them:
128 is fully opaque there. In a picture viewer they look gray and upside down.

## 2. Plain words

Drawn with the game's font, such as `START` and `MEMORY CARD`. They stay as they are.
