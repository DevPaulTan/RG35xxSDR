<p align="center"><img src="docs/logo_256.png" width="160" alt="RG35xx SDR logo"></p>

<h1 align="center">RG35xx SDR</h1>

<p align="center">A pocket world-band radio for Anbernic RG35XX handhelds.<br>
Listen to thousands of online receivers over Wi-Fi, or plug in your own RTL-SDR dongle.</p>

<p align="center"><img src="screenshots/v11_radio_screen.png" width="640" alt="Radio screen: shortwave broadcast band on a KiwiSDR"></p>

## ⬇️ Download

**[Get the latest version](https://github.com/DevPaulTan/RG35xxSDR/releases/latest)**, then under **Assets** download `RG35xxSDR-vX.X.X.zip`.

1. Unzip it. Inside is an `APPS` folder.
2. Copy everything inside `APPS` into `Roms/APPS` on your SD card (the card your other apps are on). This puts `RG35xxSDR.sh`, the `RG35xxSDR` folder and the menu picture `Imgs/RG35xxSDR.png` in place.
3. Start **RG35xxSDR** from **App Center**.

Updating from an older version: copy the new files over the old ones. Your favourites and settings are kept.

**Devices:** RG35XX Plus and RG35XX H on the stock Anbernic firmware. The button layout is detected automatically.

## What it does

- **Online receivers:** browse and connect to public **KiwiSDR** (HF 0-30 MHz), **OpenWebRX** and **Airspy SpyServer** receivers (HF, VHF, UHF) around the world. The KiwiSDR list combines several directories with duplicates removed. Lists are sorted by country or distance.
- **Your own dongle:** plug an **RTL-SDR** into the USB-C port. No setup or driver install needed.
- **Modes:** AM, SAM, LSB, USB, CW, NFM, WFM. FM stereo on the dongle and on OpenWebRX+.
- **Spectrum and waterfall** with zoom, band pages and a tuning needle.
- **Favourites** for both receivers and individual stations.
- **Smart features** that do the tuning work for you (below).
- **Listener count:** the bottom bar shows how many people are on the receiver. Green = you control the tuning, orange = a shared SpyServer where someone else does.
- **Extras:** Morse (CW) decoder, SSTV picture decoder, song recognition, world clock and map, sleep timer, screen-off timer and screen-off listening, Bluetooth headphones (AirPods controls included), and a live monitor to see and control the app from a PC or phone browser.

## Smart features

### ATS: auto scan
<img src="screenshots/v11_station_markers.png" width="420" align="right" alt="ATS station markers across the shortwave bands">

Press **Select + A**. ATS reads the waterfall that is on screen and finds every station in it, then hops between them.

- It works on any band, at any zoom, on every receiver type.
- It stays on a station while it's heard and moves on after a few seconds of silence. A closed squelch counts as silence.
- **Left / Right** jump to the previous / next station instead of tuning one step.
- At the edge of the view it carries on into the next stretch of the band. On the dongle it goes to the next band page.
- On a shared OpenWebRX receiver it never changes the band by itself, because other listeners use that band too. It only does so when you press Left / Right.
- The dial lands where each mode needs it: on the carrier for AM and CW, in the middle for FM, on the edge of the voice for USB / LSB. AM broadcast snaps to the 5 / 9 / 10 kHz raster.
- Zoomed out on a KiwiSDR, a station is only roughly known. ATS quietly takes a closer look at it, then lands exactly on it.

The **ATS** badge under the mode shows what it's doing: grey outline = off, orange = searching, green = on a station.

### Station markers
While ATS is on, a small **Y-shaped marker** sits above every station it found. The colour shows how strong the station is, in the same colours as the S-meter. Grey means weak. The station you're tuned to gets a bigger marker, with the needle running down its stem. You can see at a glance where the stations are, and how loud they'll be, before you tune.

### AMS: auto mode and step
Press **Y**. With AMS on, the band you're in sets the mode and the tuning step:
- 31 m broadcast: AM with 5 kHz steps
- FM broadcast: WFM with 100 kHz steps
- Airband: AM with 25 kHz steps
- 2 m amateur: NFM with 12.5 kHz steps
- 20 m amateur: USB with 1 kHz steps

It switches when you tune from one band into another, when you change band and when you connect to a receiver. Inside a band it leaves your own choice alone. The **AMS** badge flashes when it changes something.

The band plan follows the receiver's region. For example, Japanese FM (76-95 MHz) is WFM, wireless-microphone bands in Asia-Pacific are NFM, and amateur FM and SSB sub-bands get their own modes.

ATS and AMS are off at first. Whatever you set is remembered the next time you start the app.

### Live Caption (speech to text)
<img src="screenshots/v11_live_caption.png" width="320" align="right" alt="Live Caption language list">

Press **X** to turn spoken audio into captions on the waterfall. Press **Select + X** for big captions.

It runs **on the device** with sherpa-onnx, so there's no cloud and no account. Pick and download a language once in **Settings > Speech to text > Live Caption**:
- **English (best)** and **English (fast)**
- French, German, Spanish, Russian, Chinese (Mandarin), Italian, Portuguese, Dutch, Swedish, Turkish, Indonesian, Bulgarian, Slovak, Estonian, Korean and more

Downloads are about 30-150 MB each.

English (ATC) models for air-traffic control are listed too. They aren't downloaded by the app: see [ATC caption model](#atc-caption-model).

### Song recognition
<img src="screenshots/songs_result.png" width="320" align="right" alt="Recognised songs list">

Press **Select + R2** on a music station to find out what's playing. The app makes a small fingerprint of the sound on the device. Only that fingerprint is sent for the lookup, never the audio. Recognised songs are kept in a list with the station and time.

### Squelch, noise reduction and the decoders
- **Squelch** (Select + Left / Right) silences the noise between transmissions.
- **Noise reduction** (Select + Up / Down) cleans up weak AM / SSB.
- **Morse decoder** (A + B) shows CW as text. Switching to it moves the dial onto the loudest Morse tone nearby.
- **SSTV decoder** (B + Y) draws slow-scan TV pictures.

<br clear="right">

## Favourites

<img src="screenshots/v11_favourites.png" width="420" align="right" alt="Favourites with stations and receivers">

The START menu has three sections: **Favourites**, **Local** (your dongle) and **Online**. Open or close a section with **A** on its heading; the app remembers which are open.

- **Save a station:** **Up + X + Y**, in any order. This saves the frequency, mode, filter and receiver, from any receiver including your dongle.
- **Save a receiver:** **X + Y** on the radio screen, or **Y** in a receiver list.
- **Use them:** START > Favourites. Picking a station tunes it, and connects to its receiver if that's a different one.
- **Sort:** **X** sorts by date added, name, country, distance, type or frequency.
- **Remove:** **L2** removes the highlighted favourite. **L2 + R2** twice clears a whole section.

<br clear="right">

## RTL-SDR dongles

Plug the dongle into the USB-C port (an OTG adapter or a USB-C dongle), then pick **START > Local > RTL-SDR dongle**. The driver comes with the app, so there is nothing to install.

| Dongle | Works | HF (below 24 MHz) |
|---|---|---|
| RTL-SDR Blog **V4** / **V4 Lite** | yes (tested) | yes, built-in upconverter |
| RTL-SDR Blog **V3** | yes | yes, direct sampling, switched on automatically |
| NooElec NESDR and other R820T / R828D sticks | yes | with direct-sampling mods only |
| Older sticks (E4000, FC0012, FC0013, FC2580 tuners) | yes | no, smaller range |

Every dongle built on the RTL2832U chip is recognised. That's 42 USB IDs, the same list as the RTL-SDR Blog driver. The dongle screen has **Gain** (auto or manual), **Sample rate**, **PPM** correction and **Bias-T** (to power an LNA or active antenna).

Only the V4 Lite has been tested on a real device so far. If your dongle works, or doesn't, please [open an issue](https://github.com/DevPaulTan/RG35xxSDR/issues) with its model. Other SDRs (Airspy, HackRF, SDRplay) need different drivers. You can still listen to them through a SpyServer.

## How to use

1. **Start:** the app opens on the START menu. Pick a favourite, a receiver list under **Online**, or your dongle under **Local**. **Left / Right** fold and unfold the sections.
2. **Tune:** **Left / Right** move the dial and **Up / Down** change the step size. **L1 / R1** jump between bands. **L2 / R2** zoom the waterfall.
3. **Mode and filter:** **B** changes the mode, **A** the filter width. Or turn on **AMS** (Y) and let the band decide.
4. **Find stations:** turn on **ATS** (Select + A) and use Left / Right to hop between them.
5. **Lock the buttons** for your pocket: **Select + Menu**. **Select + B** turns the screen off and the radio keeps playing.

<p align="center"><img src="screenshots/v11_menu.png" width="420" alt="START menu"> <img src="screenshots/v11_settings.png" width="420" alt="Settings"></p>

## Controls

<p align="center"><img src="screenshots/v11_controls_help.png" width="420" alt="Controls help"> <img src="screenshots/v11_controls.png" width="420" alt="Controls settings"></p>

- **See them:** START > **Controls help** lists every button and combo, and always shows your current setup.
- **Change them:** **Settings > Controls**. Pick a function, press **A**, then hold the new button or up to **3 buttons together**. Press **Y** to put one function back to default. Changed bindings are shown in blue, defaults in grey.
- **Reset everything:** if you get lost, hold **Right + Y + B + A** together for 2 seconds. All controls go back to default.
- **Button layout:** Settings > **Buttons (all apps)** picks the RG35XX Plus or H layout. Auto detects it.
- **RG35XX H sticks:** the left stick tunes and changes the step, and the right stick sets squelch and noise reduction. Pressing the left stick (L3) opens the world clock, and pressing the right stick (R3) opens song recognition. All of these can be remapped, or a stick can be turned off, in the **Joysticks** section of Settings > Controls.

## Live monitor and SSH (optional)

Both are off by default and are found in **Settings > Debugging**.

- **Live monitor:** open the address shown (`http://<device IP>:8090`) in a browser on the same Wi-Fi and enter the PIN. You see the screen, can press every button and combo, use every feature from a panel, read the log and hear the sound. On a phone it has a handheld-style landscape view.
- **SSH server:** log in with a key only (no passwords). **How to connect from a PC** on the same page walks you through it. If the firmware already uses port 22, the app uses 2222.

Use them only on a network you trust.

The full default list is in **[BUTTONS.md](BUTTONS.md)**.

## Build from source

Built in Ubuntu 22.04 (WSL works). Its glibc matches the device. An aarch64 cross compiler is needed:

```
make pc        # PC version for testing (SDL2 window)
make rg        # device binary
make dist      # dist/APPS ready to copy to the SD card
```

The prebuilt third-party libraries (RTL-SDR driver, onnxruntime, sherpa-onnx, Bluetooth / PulseAudio modules, dropbear) are not in the repository. Take them from the release zip and put them under `package/`. `tools/build_rtlsdr.sh` rebuilds the RTL-SDR driver from its source.

## ATC caption model

The **English (ATC v1)** caption model is trained for air-traffic-control radio. It's a separate download on the release page (`atc-v1-model.zip`) because of its training data's terms: **non-commercial and research use only**. Unzip it into `RG35xxSDR/stt/models/` and pick it in Live Caption.

## Please be kind to receiver owners

Public KiwiSDR, OpenWebRX and SpyServer receivers are run by volunteers and have only a few listener slots. Disconnect when you're done. On an OpenWebRX receiver, changing the band changes it for everyone listening. On a shared SpyServer the app shows the window you may tune in and doesn't fight the owner's tuning.

Rules on what you may listen to differ between countries. Please follow your local regulations.

## Licence

**RG35xx SDR 1.1.0 and later** are under the **[PolyForm Noncommercial License 1.0.0](LICENSE)**.
- **You may:** use it, share it and change it for any non-commercial purpose: personal use, hobby, study, research, clubs and charities.
- **You must:** keep the copyright notice and credit, and pass on the licence terms with every copy.
- **You may not:** sell it, bundle it with something you sell, or use it commercially without written permission.

Version 1.0.0 was released under the MIT License and stays under it.

Third-party parts keep their own licences: see **[NOTICE](NOTICE)**. They include:
- **RTL-SDR Blog driver** (GPL-2.0). It runs as a separate program, and its source is linked in NOTICE and attached to each release.
- **sherpa-onnx** (Apache-2.0)
- **ONNX Runtime** (MIT)
- **GNU Unifont**
- **Natural Earth** and **timezone-boundary-builder** (ODbL) map data

Anbernic, RG35XX, KiwiSDR, OpenWebRX, Airspy, RTL-SDR Blog, Shazam and Spotify are trademarks of their owners. This is an independent project, not affiliated with or endorsed by any of them.

## Support

Made by **DevPaul**. If you enjoy it, you can support development on **[Ko-fi](https://ko-fi.com/devpaul21)** or with the **Sponsor** button on this repo. Bug reports and dongle test results are very welcome in [Issues](https://github.com/DevPaulTan/RG35xxSDR/issues).
