# RG35XX Plus buttons (stock firmware 1.1.5)

Numbers as SDL reports them on the device (no longer shown on screen; each
press is still written to log.txt as "joy button N down"). Mapping lives in
`btn_map` in `src/main.c`.

## Main screen

| Button        | SDL input | Action in code | Function |
|---------------|-----------|----------------|----------|
| D-pad Up      | HAT 1     | `A_UP`         | Larger tuning step |
| D-pad Down    | HAT 4     | `A_DOWN`       | Smaller tuning step |
| D-pad Left    | HAT 8     | `A_LEFT`       | Tune down (hold = fast); with ATS on: previous station |
| D-pad Right   | HAT 2     | `A_RIGHT`      | Tune up (hold = fast); with ATS on: next station |
| A             | BTN 0     | `A_A`          | Filter width |
| B             | BTN 1     | `A_B`          | Mode: AM, SAM, LSB, USB, CW, NFM (+ WFM on OpenWebRX) |
| X             | BTN 3     | `A_X`          | Captions (speech to text) on/off - language in Menu > Settings > Speech to text (squelch is Select + Left/Right only) |
| Y             | BTN 2     | `A_Y`          | Auto mode on/off: band changes (and turning it on, and tuning with Left/Right from one band into another, e.g. AIRBAND -> FM RADIO; not on OpenWebRX, whose band is its profile) also set mode, filter and tuning step (FM 100k, MW 9k / 10k in the Americas, SW 5k, SSB 1k, CW 100 Hz, NFM 12.5k, marine/airband 25k); a slightly-off AM/FM/NFM frequency is nudged onto its channel. Auto off: the step never changes. Shown as a green AMS box under the mode while on; it flashes (solid / outline, 2 s) each time Auto changes the mode or step (STR now sits at the top right, right of the Bluetooth battery) |
| L1            | BTN 4     | `A_L1`         | Previous band |
| R1            | BTN 5     | `A_R1`         | Next band |
| L2            | BTN 9     | `A_L2`         | Waterfall zoom out |
| R2            | BTN 10    | `A_R2`         | Waterfall zoom in |
| Select        | BTN 6     | `A_SELECT`     | Mute (also works while locked; with the screen off it wakes the screen instead) |
| Start         | BTN 7     | `A_START`      | Menu; while the Morse decoder or SSTV is on: its settings |
| Menu          | BTN 8     | `A_MENU`       | Menu |
| Volume -      | BTN 13    | `A_VOLDN`      | App volume down (every screen, hold to repeat, works while locked) |
| Volume +      | BTN 14    | `A_VOLUP`      | App volume up (every screen, hold to repeat, works while locked) |
| Power         | system    |                | Not used by the app |
| Select + Menu | BTN 6+8   |                | Lock / unlock buttons |
| Select + B    | BTN 6+1   |                | Screen off (radio keeps playing); any button except volume and L1/R1/L2/R2 turns it on |
| Select + Start| BTN 6+7   |                | Exit app |
| Select + Left / Right | BTN 6+HAT |          | Squelch level down / up (hold repeats) |
| Select + Up / Down    | BTN 6+HAT |          | Noise filter level up / down (hold repeats) |
| Left stick (radio screen) | AXIS 0/1 |       | RG35XX H only: own buttons L-STICK LEFT/RIGHT = tune, UP/DOWN = tuning step (remappable); in menus and lists it moves like the D-pad. D-pad combos (e.g. Up + X + Y) stay on the D-pad |
| Right + Y + B + A (hold 2 s) | | | Reset ALL controls to default (anywhere; the Controls page "Reset all" row asks: A twice) |
| Settings > Controls, JOYSTICKS section | | | RG35XX H only (after RADIO: MODE AND SOUND): "Left stick ON/OFF" + its rows, "Right stick ON/OFF" + its rows (A toggles, Y = ON). OFF = that stick does nothing anywhere and its rows / help lines are hidden. Saved in controls.cfg (left_stick= / right_stick=) |
| Right stick Up / Down    | AXIS 3 |          | RG35XX H only: noise filter level up / down (hold repeats, radio screen; remappable in Settings > Controls as R-STICK UP/DOWN) |
| Right stick Left / Right | AXIS 2 |          | RG35XX H only: squelch level down / up (hold repeats, radio screen; remappable as R-STICK LEFT/RIGHT; ignored while the screen is off) |
| Press the left stick (L3)  | BTN 9  | `BM_L3` | RG35XX H only: world clock open / close (remappable in Settings > Controls > JOYSTICKS as L-STICK PRESS; SELECT + L2 still works). Off with "Left stick OFF". Wakes the screen when it is off |
| Press the right stick (R3) | BTN 12 | `BM_R3` | RG35XX H only: song recognition open / close, also while the song page is open (remappable as R-STICK PRESS; SELECT + R2 still works). Off with "Right stick OFF". Wakes the screen when it is off |
| Select + X    | BTN 6+3   |                | Big / normal captions (speech to text; only while captions are on) |
| Select + A    | BTN 6+0   |                | ATS auto scan on/off (off at every start; see below) |
| Select + R2   | BTN 6+R2  |                | Song recognition page on/off (Shazam; see below) - shown in place of spectrum + waterfall |
| Select + Y    | BTN 6+2   |                | Sleep timer: Off -> 30 -> 60 -> 120 min -> Off. The radio exits when it runs out; a stopwatch + minutes left show next to the lock icon. Off at every start |
| Select + L2   | BTN 6+L2  |                | World clock on/off: wireframe world map (day/night, 15-degree grid) with your position and the receiver's as dots, both local times, time difference and distance - shown in place of spectrum + waterfall |
| X + Y         | BTN 3+2   |                | Save current receiver to favourites |
| Up + X + Y    | Up+3+2    |                | Save current station (frequency, mode, filter + receiver) to favourites, in any order |
| A + B         | BTN 0+1   |                | Morse decoder on/off |
| Y + B         | BTN 2+1   |                | SSTV picture decoder on/off |
| Start + X     | BTN 7+3   |                | FM stereo / mono (WFM on OpenWebRX+ receivers) |

X, Y, A, B, Select and (on the radio screen) Start act when released, so
starting a combination doesn't also trigger them (Select + a direction never
toggles mute; Start + X never opens the menu).

**Captions.** X turns captions on. Menu > Settings > Speech to text:

| Item | What it does |
|---|---|
| Captions | ON / OFF (same as X) |
| Caption size | NORMAL / BIG (same as Select + X) |
| Live Caption  > | The language spoken on the radio. A downloads it or uses it, L2 twice deletes it. English: "fast" shows words almost at once (about 60% right), "best" is about 85% right but 1-2 s late |

Korean is the least accurate caption language.

**FM stereo (STR).** Only on OpenWebRX+ receivers (version 1.2.129 or newer)
that offer the BCFM decoder, in WFM. The app then always receives stereo and
checks whether the station really broadcasts it: L and R clearly different
but related, for 2 s. A green **STR** badge under the mode appears only then
(outlined = stereo station played as mono, filled = playing stereo). It stays
until you tune elsewhere. Mono at every start; Start + X switches. With Stereo
on, a station without STR still plays mono, so you never get the hiss a mono or
weak station has in its stereo channel. Plain OpenWebRX and KiwiSDR receivers
are mono only (no STR).

**ATS auto scan (Select + A).** Finds the stations in the waterfall on screen
(any band, any zoom, KiwiSDR and OpenWebRX) and hops between them: it tunes to
the next station up, stays as long as it is heard, and moves on after 3 s of
silence (a closed squelch counts as silence, so the squelch level also sets how
strong a station must be to keep ATS there). Left / Right jump to the previous /
next station. The waterfall stays still while scanning; L1/R1 and L2/R2 still
change band / zoom and ATS then scans the new view (old markers vanish at once on
a zoom / band change; new ones appear after 5 waterfall lines, about 0.5 s; when
the view only slides sideways the markers slide with it). Station markers (small
funnels, like a letter Y) above the spectrum mark the stations found, in the S-meter's colours:
grey = weak (under S4, or less than 20 dB above the noise), green = medium, yellow = about S9, orange = strong, red = very strong
(on the S-meter's scale, matched to the reading of the station you are on). Each sits
where the needle lands on that station; in USB / LSB, where the needle goes to the edge,
it sits on the middle of the voice until tuned. The station tuned gets a bigger marker that the needle's triangle sits in. Where the dial goes
depends on the mode: AM on the carrier (snapped to the 9/10 kHz MW, 5 kHz SW and
8.33 kHz airband channels), CW on the carrier, NFM/WFM on the middle, USB/LSB on
the edge of the voice. Markers show at every zoom. OpenWebRX, the dongle and
SpyServer: ATS reads the receiver's own FFT bins (often far finer than the screen,
e.g. 0.6 kHz on a 10 MHz airband view), so markers are exact even zoomed out.
When the data is too coarse to place a station exactly (coarser than AM 2 kHz,
NFM 6 kHz, WFM 30 kHz, SSB 0.5 kHz, CW 0.25 kHz per point - mostly a KiwiSDR
zoomed out) the markers have thin lines: the signal is roughly there and may be several
stations. On a KiwiSDR, landing on one takes a closer look ("FINDING THE STATION",
about half a second, the waterfall pauses): the zoomed-in waterfall around it is
fetched without changing the screen's zoom, and the dial moves onto the strongest
station under the marker. Elsewhere it tunes to the rough spot (toast says ROUGH)
and R2 zooms in to fine tune. Measured (2026-12-11): KiwiSDR fully zoomed out
22/23 landings on the station; fake 10 MHz airband / MW OpenWebRX 100% (was 58%).
Dev aids: SDR_ATS_VERIFY=1 checks every KiwiSDR landing with 0.23 kHz bins,
SDR_ATS_PIXELS=1 searches the screen pixels only (the old way). Badge under the
mode: grey outline = off, blinking orange = searching, blinking green = just
landed on a station (checking it for 2 s), solid green = on a station, blinking orange outline = paused (no stations / no waterfall). Off at every
start. Dev aid: SDR_ATS_DEBUG=1 logs every hop with the list found.

ATS never wraps back to the first marker: past the last station in view it goes on
in the same direction (Right = up, Left = down; the hands-off scan follows the
direction pressed last, up when ATS is switched on). The waterfall view moves on to
the next stretch of frequencies; a KiwiSDR skips to the next band after three empty
views in a row; the dongle goes to its next band page; OpenWebRX goes to the
receiver's next band, once per press (not while holding the button, 12 s apart).
The hands-off scan never switches an OpenWebRX band, because it is shared with the
other listeners. With Auto (AMS) on, crossing into another band also sets its mode and
step. At the end of the range Left / Right stay on the station ("no more stations
above"), the hands-off scan turns round. While it is searching, the opposite direction
goes back to the station it left and searches the other way.

**Song recognition (Select + R2).** A page in place of the spectrum and
waterfall (the frequency header stays). **X** listens to the radio for 12 s
(orange bar), then asks Shazam (blinking "ASKING SHAZAM..."); a song found shows
in green and goes to the top of the list, which is kept in
`RG35xxSDR/songs.txt` (newest first, up to 500). Each row: title, artist / album
(year), when, and the frequency + mode it was heard on. **Up/Down** select,
**A** shows the details, **L2** twice deletes the highlighted song, **B** or
Select + R2 close the page.

**Song details (A).** Album cover, title, artist, album, release date, genre,
record label, when and where (frequency, mode, receiver) you heard it, and the
lyrics. Up/Down scroll the lyrics, Left/Right go to the previous / next song,
L2 twice deletes it, A or B go back to the list, X goes back and recognises.

**Share to your phone (Y in the details).** Shows a QR code: open the iPhone
camera, point it at the code, tap the link. Left/Right choose where it opens:
SHAZAM (the song's page in the Shazam app; only for songs Shazam recognised
after details were saved), APPLE MUSIC (the song itself for older songs looked
up in iTunes, otherwise a search), SPOTIFY or YOUTUBE (a search for artist +
title). The choice is kept until the app exits. A, B or Y go back to the details.
QR codes: qrcodegen by Project Nayuki (MIT), same as the Spotify app.
Saved per song in `RG35xxSDR/songs/` (`<key>.txt` + `<key>.jpg`, removed with
the song). Cover, genre, label and release date come from Shazam; lyrics from
LRCLIB (lrclib.net, free and open; many songs, not all). Songs found before
details were saved are looked up once in Apple's iTunes search the first time
you open them (cover, album, genre, release date, length).
Left/Right still tune, so you can go to another station and press X again.
Closing the page while it listens doesn't stop it: the answer comes as a
pop-up message. Uses Shazam's own (unofficial) servers: only a small audio
fingerprint is sent, never the sound itself; it needs internet and could stop
working if Shazam changes its service. Best on FM broadcast (WFM); AM and
shortwave music works less often. Opening the world clock closes it and the
other way round. Log lines start with `[songid]`. PC test tool:
`build/pc/songid_test file.wav [start_s]`.

**Bands (L1/R1).** KiwiSDR: changes at once. OpenWebRX: switches the
receiver's band profile, sent 0.7 s after the last press and at most once per
12 s (the server bans faster switching). Band changes never change the tuning
step.

**Shared SpyServer.** A SpyServer lets only one listener (usually the first
one connected) move its radio. Everyone else can tune only inside the slice
that listener has on (about 2.7 MHz wide, e.g. 12.83-15.57 MHz). The app shows
a "SHARED SPYSERVER - TUNING ONLY x - y MHZ" panel (even with pop-ups off) when
you connect in that state, when L1/R1, Left/Right, ATS or a favourite tries to
leave the slice, and when control is lost. L1/R1 only go to bands inside
the slice. A band outside it is refused and the mode is kept (it used to set
the band's mode, e.g. USB, while the dial stayed in the FM slice, so WFM was
lost). When the other listener leaves, "you can tune all bands now" is shown.
Log lines: `[spy] ... tunes inside the owner's window`, `[spy] blocked: ...`,
`[spy] control LOST/GAINED`. Dev aid: `SDR_SPY_NOCTL=1` acts as a second
listener.

**Squelch (SQL).** Works in AM, LSB, USB and NFM; in other modes the level is
kept but greyed out. Off (SQL 0) at start. The signal must beat this level (dBm)
to open the audio. Levels 1 to 15 are spread evenly between a lowest and a highest
value set in Menu > Settings > Squelch parameters (normally -127 and -50 dBm, 5.5 dB
apart). Shown top right:
grey = off / not used in this mode, green = open, orange = closed.

**Noise filter (NR).** Turns down the steady background hiss and static
between and under voices; works on every receiver and in every mode. Shown
left of SQL (green when on). The level is saved.

| Level | Noise removed | Sound |
|---|---|---|
| NR 0 | - | Off (unchanged audio) |
| NR 1 light | about 8 dB | Natural; good starting point |
| NR 2 light+ | about 12 dB | Still natural on most stations |
| NR 3 medium | about 16 dB | Clearly quieter; voices slightly softer |
| NR 4 strong | about 20 dB | Weak SSB/AM; some "watery" sound |
| NR 5 very strong | about 24 dB | Very noisy bands only; voices can sound hollow |

The filter learns the noise in about 0.2 s after a mode change or a jump of
more than 5 kHz. It does not affect the Morse and SSTV decoders (they always
get the unfiltered audio). It cannot remove crackles from lightning or
interference that is louder than the station.

**Lock.** While locked only Select (mute), volume and Select + Menu (unlock)
work. A red padlock shows next to the frequency and LOCK in the bottom bar.

**Screen off.** Select + B switches the backlight off and stops drawing; the
radio keeps playing. Any button except volume and L1/R1/L2/R2 turns the screen
back on; that press does nothing else, and no button acts until all are
released. Volume buttons only change the volume and leave the screen dark
(locked or not). L1/R1/L2/R2 do nothing while the screen is off. Works while locked too: the lock stays on. The backlight is
switched back on when the app exits. log.txt lists which backlight control
worked ("screen: ..." lines).

**Morse decoder.** Switches to CW with the 500 Hz filter and a 100 Hz step. The
loudest Morse tone of the last 3 seconds (heard in USB, LSB or CW) is tuned onto
the 500 Hz pitch, so the station you were hearing stays audible instead of
falling outside the narrow filter. Changing to CW with B does the same. Turning
the decoder off restores the previous mode, filter and step, still on that
station (at a 500 Hz tone in USB / LSB). Tone and speed
are found automatically, and so is the sender's spacing between letters and
words. Decoded text appears where the live captions do: over the lower half of
the waterfall in the caption font, size, line spacing and colour (up to 4 lines),
with a thin line on top showing tone, speed, SNR, a key lamp and tuning hints
(also on top in LARGE). The spectrum stays visible. Text size LARGE
(decoder settings) works like big captions: the whole waterfall becomes the text
screen. If captions are on as well, the Morse text moves up so both are visible.

Tune so the CW trace sits on the red dial line (use step 10 or 100 Hz). A
correctly tuned signal is heard at a 500 Hz tone. If the signal is off to one
side, the panel shows an orange hint such as `TUNE +200 HZ`: tune up (or down)
by that much (or use Centre on signal now / Auto-centre, below), or the signal
sits at the edge of the 500 Hz filter and decodes badly.

**SSTV pictures (Y + B).** Keeps your frequency and switches to USB with the
2.8 kHz filter; turning it off restores the previous mode and filter (the
Morse decoder is switched off while SSTV is on, and the other way round). Tune
to an SSTV frequency in USB, e.g. 14.230 MHz (busiest), 14.233, 21.340, 28.680,
7.171 or 3.845 MHz. A picture starts by itself when its VIS header is heard;
Martin M1/M2, Scottie S1/S2/DX, Robot 36/72 and PD 50-290 are decoded. The
picture replaces the spectrum and waterfall and is drawn line by line (a blue
line marks progress). Finished pictures are saved as
`RG35xxSDR/pictures/sstv_<date>_<time>_<mode>.bmp`. TONE on the right of the
panel is the audio tone heard; SSTV is 1200-2300 Hz, so a value far outside
that means you are tuned off.

## SSTV settings (Start, while SSTV is on)

Not part of the menu: it opens only from the SSTV screen. Up/Down move,
Left/Right change the highlighted setting, A selects, B or Start go back to the
picture. Settings are saved.

| Setting | Values | What it does |
|---|---|---|
| Turn SSTV off | (action) | Same as Y + B; closes the settings |
| Save picture now | (action) | Saves the picture as it is now; a picture still coming in is saved up to the last line received (useful when a picture fades out) |
| Auto-save | ON / OFF | Saves every finished picture by itself. OFF: a message says when a picture is complete; use Save picture now to keep it |
| Saved pictures | (page) | Viewer for `pictures/`, newest first (see below) |
| Picture size | FIT / FULL SCREEN | FULL SCREEN hides the frequency and status bars so the picture is as big as possible |
| Mode | AUTO / Martin M1 ... PD 290 | The mode Start receiving now uses. AUTO = the mode last heard (Martin M1 if none yet). Pictures with a VIS header always start by themselves in their own mode |
| Start receiving now | (action) | For a picture already under way (you tuned in after its start): decodes from now on in the Mode above, finding the line timing from the sync pulses; the picture fills from the top |
| Clear and wait for next picture | (action) | Throws the picture away and waits for the next one |

**Saved pictures viewer:** Left/Right (or Up/Down) previous / next, L1 / R1
newest / oldest, X deletes the picture shown (press X twice), Y + X deletes ALL
saved pictures (asks first: press Y + X again within 4 s), B back to the SSTV
settings, Start / Menu close.

## Menu (Start / Menu)

The menu remembers where you were. Its pages are: the main menu, Favourites,
the KiwiSDR list, the OpenWebRX list and Controls help.

- **Menu / Start** on the radio screen reopens the page you were last on, with
  the same line highlighted (e.g. the KiwiSDR list, on the receiver you used).
  While the Morse decoder is on, Start opens the decoder's settings instead
  (Menu still opens the menu).
- **Menu / Start** on any page closes the menu (the page is remembered).
- **B** goes back one level: a page goes to the main menu, on the line that
  opened it; B in the main menu returns to the radio.
- Connecting to a receiver from a list or from Favourites also remembers that
  page. Resume and B in the main menu go back to the main menu.
- Receiver rows (dongle, KiwiSDR, OpenWebRX, SpyServer): Left = OFF, Right = ON.
  A dropped connection shows OFF (red); Right connects it again. Pressing A on
  the receiver that is already playing does not reconnect it.

Up/Down move, A selects.

## Settings (Menu > Settings)

Up/Down move, Left/Right change ON/OFF items, A selects or opens, B goes back
one level (Wi-Fi / Bluetooth -> Settings -> menu). Settings are saved.

| Item | What it does |
|---|---|
| Clock format | 12-HOUR / 24-HOUR. The clock (bottom right) shows seconds, e.g. `FRI 13 NOV  8:41:05 PM` |
| Set device clock from internet | ON: at every start the app sets the RG35XX's own clock (stuck in 2022) to internet time (NTP; falls back to the location lookup's time). Kept after exit; with no clock battery it resets at power-off |
| Squelch parameters  > | Lowest (SQL 1, down to -145 dBm) and Highest (SQL 15, up to -10 dBm): Left/Right change them by 1 dB, hold for faster. Shows the signal right now and all 15 levels. A on Reset goes back to -127 / -50 |
| Speech to text  > | Captions and main language (see Captions above) |
| Wi-Fi  > | Page below; shows the network in use |
| Bluetooth  > | Page below; shows the device the radio sound goes to |

**Wi-Fi page:** Wi-Fi ON/OFF (switching off asks first: the radio needs
Wi-Fi), Scan for networks, then your saved networks with signal strength
(CONNECTED in green, OUT OF RANGE greyed). A on a network connects to it; the
radio reconnects by itself afterwards. New networks (needing a password) are
still added in the stock firmware's settings.

> **Bluetooth is switched off in this version** (`BT_ENABLED 0` in
> `src/main.c`): on the stock firmware the AirPods paired, connected and received
> the A2DP stream (SBC down to 105 kbit/s mono, full volume, Realtek coex A2DP
> report accepted), but never played the radio - on 5 GHz and 2.4 GHz Wi-Fi.
> Forum reports say Bluetooth on this firmware only works for controllers. The
> code below is kept; set `BT_ENABLED 1` to try again.

**Bluetooth page:** Bluetooth ON/OFF, Radio sound to Bluetooth ON/OFF, Scan for
devices (15 s; put the device in pairing mode first - AirPods: open the case
and hold the button on the back until the light flashes white), then the
devices: A on a NEW device pairs and connects it, on a PAIRED one connects, on
a CONNECTED one disconnects. L2 forgets a device (press L2 twice). SOUND HERE =
the radio plays through it. The last audio device is reconnected at start. If
the Bluetooth sound fails or the device goes away, sound returns to the
speaker.

**AirPods page:** A on *connected* AirPods (marked `>`) opens it:
Battery (left, right, case; `+` = charging), Wearing (both / one / none / in
the case), Noise control (Left/Right: OFF, NOISE CANCELLATION, TRANSPARENCY,
ADAPTIVE; AirPods Pro 1st gen have no Adaptive) and Disconnect. B goes back.
This uses Apple's private accessory protocol (own implementation from the
packet layouts documented by the LibrePods project; no LibrePods code), on a
second Bluetooth channel next to the sound. Unofficial: an AirPods firmware
update could change it. Log lines start with `[airpods]`.

**Bluetooth sound** uses bluez-alsa in `RG35xxSDR/bt/` (only runs while the
app runs). The first time, the app adds one permission file to the OS card:
`/etc/dbus-1/system.d/bluealsa.conf` (kept; there is no menu item to remove it,
so it can't be removed by accident - delete that file by hand to undo). Logs:
`log.txt` (`[netctl]` lines) and `bt/bluealsa.log`.

**Main menu categories**: FAVOURITES, LOCAL and ONLINE. All three start
collapsed; A on a heading opens or shuts it, and that is remembered.

**FAVOURITES** has two sections, STATIONS and RECEIVERS, also collapsed at
first and remembered.
- STATIONS: a frequency + mode + filter on one receiver (any receiver, the
  local RTL-SDR too), saved with Up + X + Y on the radio screen, in any
  order (the step / ATS jump Left makes on the way is undone, on the dongle
  the PPM change from X + Left too; with ATS on, ATS stays on the saved
  station). A tunes to it, connecting to its receiver first
  if another one is playing. An OpenWebRX station only tunes if that receiver
  is on the station's band now (the app never switches a shared band: L1/R1).
  Saved in `stations.txt`.
- RECEIVERS: saved with X + Y (or Y in Browse). A connects.
Each line shows the country on the right (yellow), taken from the KiwiSDR /
OpenWebRX lists saved on the card. X cycles the sort (date added, name,
country, distance, type, frequency) for both sections. L2 removes the
highlighted line, L2 + R2 clears the section the cursor is in (asks first:
press L2 + R2 again within 4 s).

## Morse decoder settings (Start, while the decoder is on)

Not part of the menu: it opens only from the Morse decoder screen. Up/Down
move, Left/Right change the highlighted setting, A selects (or steps through
the values), B or Start go back to the decoder. Settings are saved.

| Setting | Values | What it does |
|---|---|---|
| Turn decoder off | (action) | Same as A + B; closes the settings |
| Centre on signal now | (action) | Tunes so the signal sits in the middle of the CW filter (500 Hz tone); closes the menu so you see the result |
| Auto-centre | OFF / ON | Keeps a steady signal centred by itself (after 1.5 s off-centre, at most every 3 s, not while you tune by hand). Shows AUTO-CENTRE on the panel |
| Sensitivity | LOW / NORMAL / HIGH | LOW prints only clear signals (little junk from noise); HIGH tries harder on weak signals but prints more stray letters |
| Speed | AUTO / 5-50 WPM | AUTO follows the sender. A locks the current speed; Left/Right adjust (hold repeats, below 5 = AUTO). Shows FIXED on the panel |
| Word spacing | AUTO / STANDARD | AUTO learns how long the sender's letter and word gaps are; STANDARD uses the textbook 5 dots |
| Filter | 250 / 500 / 1000 Hz | CW filter width (same as A in CW mode); 250 Hz separates close stations. CW mode only |
| Text size | NORMAL / LARGE | Normal: 6 lines of 52 letters; large: 4 lines of 34 |
| Clear decoded text | (action) | Empties the text panel |

## Browse screens (KiwiSDR / OpenWebRX lists)

Up/Down move, L1/R1 page, A connects, Y saves to favourites, X cycles the sort
order (Country A-Z by default, then Distance, then Name A-Z; Distance is
skipped while the location is unknown), Select toggles free-slots-only
(KiwiSDR list only), Start re-downloads the list, B goes back to the main menu,
Menu closes (Menu again comes back to the list).
