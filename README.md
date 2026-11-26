# RG35xx SDR

## ⬇️ Download

**[Click here for the latest version](https://github.com/DevPaulTan/RG35xxSDR/releases/latest)**, then under **Assets** click `RG35xxSDR-vX.X.X.zip` to download it.

1. Unzip it. Inside is an `APPS` folder.
2. Copy everything inside `APPS` into `Roms/APPS` on your SD card.
3. Start the app from **App Center** on your device.

A shortwave / web-SDR radio app for Anbernic RG35XX handhelds. It connects over Wi-Fi to public **KiwiSDR** and **OpenWebRX** receivers around the world and turns the handheld into a pocket world-band radio.

- Browse and favourite receivers worldwide; spectrum and waterfall display
- AM, SAM, LSB, USB, CW, NFM, WFM (FM stereo on OpenWebRX+ receivers)
- ATS auto scan, squelch, noise reduction
- Morse (CW) decoder and SSTV picture decoder
- On-device speech-to-text captions (sherpa-onnx)
- Song recognition, world clock, sleep timer, screen-off listening
- Bluetooth audio output

## Install

1. Download the latest zip from [Releases](../../releases).
2. Copy `RG35xxSDR.sh` and the `RG35xxSDR` folder into `Roms/APPS` on the SD card.
3. Start **RG35xxSDR** from the App Center.

Button reference: [BUTTONS.md](BUTTONS.md).

## Build

Built inside WSL Ubuntu 22.04 (glibc matches the device) with an aarch64 cross compiler:

```
make pc rg dist
```

The prebuilt third-party libraries (onnxruntime, sherpa-onnx, Bluetooth/PulseAudio modules) are not in the repository. Take them from the release zip and place them under `package/` before running `make dist`.

## Notes

Please be considerate to receiver owners. Public KiwiSDR/OpenWebRX receivers are run by volunteers and have a limited number of slots.

## Licenses

App code: MIT (see [LICENSE](LICENSE)). Bundled third-party libraries keep their own licenses; see the `licenses/` folders in the release.

## Support

If you find this useful, you can support development via the **Sponsor** button on this repo.
