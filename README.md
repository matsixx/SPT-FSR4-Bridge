# FSR4 Bridge - AMD FSR4 for SPT

Routes the game's FSR3 upscaler to **AMD FSR4** (or the latest **FSR 3.1.x** as a fallback) via a
native D3D11 -> D3D12 bridge. For SPT 4.1 and SPT 5.0, each with its own download. This is built using the latest FSR SDK, so it supports FSR 4.1.1 which works with RDNA3.

If your card does not support FSR4 and you select it, it will auto fallback to 3.1.x.

## How to Use

1. In the game's **Graphics** settings, select an **FSR3** quality mode
2. In the BepInEx **config** (F12 ConfigurationManager, or edit
   `BepInEx/config/com.matsix.fsr4bridge.cfg`), set **Enable FSR4 = true**.

## BepInEx Config

- **Enable FSR4** - the master toggle.
- **FSR4 Model** - which of AMD's FSR4 models draws: **FP8**, **INT8** or **INT8 Lite**. **Automatic** (the default) is the one
  AMD picks for your graphics card. The mod looks at your card and driver when the game starts and only lists what they can
  run: AMD's own pick and everything below it. If that leaves only one model, the setting isn't there.
  - A lower model is not always faster: on an RX 9070 XT, INT8 takes about twice as long as FP8 and INT8 Lite about the same.
  - INT8 Lite comes from AMD's driver, so it needs a recent one.
  - It applies at once. If a model doesn't work on your card, the mod goes back to AMD's pick and says so in the log.
  - The line `[FSR4] active` in `BepInEx/LogOutput.log` names the version and model that is really running.
- **Sharpness** (0–1) - RCAS post-sharpen. FSR4 is smoother than FSR3 by design (bypassing the game's
  own FSR3 sharpen pass too), so raise this (~0.6–0.9) if edges look soft.
- **Native AA** - Toggle between native resolution AA and upscaled AA

## Frame Generation

AMD FSR frame generation puts a generated frame between every two the game renders, for about twice the frames
on screen. It works from FSR4's own inputs, so **Enable FSR4** must be on too.

In the config's **Frame Generation** section, set **Enable Frame Generation = true**. You can switch it on and off
while you play, no restart needed. The very first time, the game may stand still for a few seconds while your graphics
driver prepares it.

- The game has to run in Borderless or Windowed. In exclusive full screen it waits.
- It needs `BepInEx/patchers/FSR4Bridge.Preloader.dll`, which gets it ready before the game opens its window.
- **Async Compute** - generate frames on the graphics card's compute queue. Can be faster.
- **Keep UI Out Of Generated Frames** (advanced) - keeps the HUD, menus and inventory from being warped. It only
  works when the game resolution matches the window's.
- Frames are only generated while FSR4 upscales (raids, hideout); menus are shown as they are.
- Flatscreen only: it stays off with SPT-VR installed.
- On a 60 Hz monitor it only pays off with the game capped at 30 fps; a high refresh monitor gets the most from it.
- An in-game FPS counter shows the frames the game renders; the generated ones show in AMD's overlay.

## SPT-VR Support

You will need to be on version 1.3.1+ of SPT-VR for this bridge to work. I had to add special support for the VR mod since it changes
a lot of upscaler code.

## Installing

Extract the release for your SPT version into your SPT folder. You should end up with:

- `BepInEx/plugins/FSR4Bridge/` - the mod, with its native DLLs in `native`
- `BepInEx/patchers/FSR4Bridge.Preloader.dll` - only needed for frame generation

## Building

`dotnet build FSR4Bridge.sln -c Release` builds the mod and its preloader for both versions into `bin/Release/SPT41` and
`bin/Release/SPT50`. `Shared` holds the code both use, `SPT41` and `SPT50` what differs. The references come from the game folders set
as `GameFolder` in the project files (start the SPT 5.0 game once first); the 4.1 project also needs copies of
`Unity.Postprocessing.Runtime.dll` and `SPT-VR.dll` with everything made public, in `libs/` and `libs/ModSupport/`.

`native/build.bat` builds the native DLL, the same one for both versions. Nothing is copied into a game unless you add
`-p:DeployMod=true`.

## Credits

- AMD Fidelity FX SDK - https://gpuopen.com/amd-fidelityfx-sdk/
- OptiScaler - https://github.com/optiscaler/OptiScaler - the FSR4 model-selection fix (which AI model FSR4 uses at each quality
  level) uses OptiScaler's createModel signature and its preset rule (GPL-3.0). Running a lower FSR4 model than AMD picks builds on
  its knowledge of AMD's extension interface and chip families.
- Claude for a lot of the bridge logic

You can support my work on Ko-fi:
https://ko-fi.com/matsix

## License

Copyright (C) 2026 matsix

The code in this repository is free software: you can redistribute it and/or modify it under the terms of the GNU
General Public License version 3 as published by the Free Software Foundation.

It is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with it in `LICENSE.txt`. If not, see
<https://www.gnu.org/licenses/>.

The FSR4 model-selection fix follows OptiScaler (GPL-3.0), see Credits. AMD's FidelityFX SDK headers in
`native/ffx` and AMD's DLLs in `native/runtime` are AMD's and keep AMD's license.
