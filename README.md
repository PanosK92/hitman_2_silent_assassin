# Hitman 2: Silent Assassin · Native PC Recompilation

[![The view across the villa grounds at the start of Anathema in Sicily](docs/media/anathema-enhanced.png)](docs/media/anathema-enhanced.png)

**Return to Sicily in the 2002 stealth classic.** Run the original PC missions on 64-bit Windows. Switch lighting in real time, move independently of the camera and hear five missing lines from the confession at Gontranno.

[Project page](https://panoskarabelas.com/ports/hitman-2-silent-assassin/) · [GitHub Releases](https://github.com/PanosK92/hitman_2_silent_assassin/releases) · [Report a bug](https://github.com/PanosK92/hitman_2_silent_assassin/issues)

## Play on Windows

You need Windows x64, Direct3D 12 or Vulkan and your own copy of the [English Steam edition of Hitman 2: Silent Assassin](https://store.steampowered.com/app/6850/).

1. **Install the original game.** Install Hitman 2: Silent Assassin in English through Steam. Keep Steam running and sign in with the account that owns the game.
2. **Open the recompilation.** [Download `hitman_2_silent_assassin_windows.exe`](https://github.com/PanosK92/hitman_2_silent_assassin/releases/latest/download/hitman_2_silent_assassin_windows.exe). Run it from its own writable folder, separate from the Steam installation.
3. **Check the game path and press Play.** The launcher looks for the Steam installation. If the path is blank, select `hitman2.exe` in the original game folder. Choose your settings and press Play.

The launcher and runtime libraries come in one executable. The executable does not include the remastered weapons, replacement textures or other optional assets shown here. The launcher checks GitHub for updates. If you accept one, it verifies the SHA-256 checksum, installs the update and restarts.

| Key | Action |
| --- | --- |
| `Ctrl+G` | Switch renderers during play |
| `Tab` | Open the equipment wheel with Modern inventory enabled |
| `F10` | Save a numbered PNG beside the executable |

## What runs under the hood?

The original Windows game ran on 32-bit x86 processors. I translated its instructions into C++ ahead of time and compiled them into a 64-bit executable. The original code still drives mission scripts, guard patrols and campaign progression.

A new platform layer handles rendering, sound and input through SDL3. The launcher lets you choose which changes to use. You can keep the original lighting and use the new controls, or switch on the advanced renderer and keep the original controls.

## Graphics

Press Ctrl+G to switch renderers during play. The enhanced view also uses optional assets for the cypress trees and terrain. The launcher controls these separately through Remaster props and Load custom textures.

| Graphics off | Graphics on |
| --- | --- |
| [![Anathema with graphics options off](docs/media/anathema-original.png)](docs/media/anathema-original.png) | [![Anathema with graphics options on](docs/media/anathema-enhanced.png)](docs/media/anathema-enhanced.png) |

Both shots were taken in 4K with a 90° field of view and the camera 3 metres behind 47. [Drag the divider on the project page](https://panoskarabelas.com/ports/hitman-2-silent-assassin/#comparison-01) or open either screenshot at full size.

- **Advanced renderer.** Deferred shading, per-pixel motion vectors and compressed texture caching. Compatible material maps add physically based shading and parallax.
- **Light and shadow.** Real-time shadows follow moving objects. Enable volumetric lighting to see shafts of sunlight between the cypress trees. Aether GI adds bounced light on Direct3D 12 GPUs with DXR 1.1.
- **Upscaling.** Choose DLSS, FSR or XeSS on supported Direct3D 12 hardware. The renderer falls back to native resolution if your selection is unavailable.
- **Display and text.** Choose the original 4:3 view or switch to 16:10, 16:9 or 21:9. HD fonts redraw menu text, subtitles and the HUD at high resolution. F10 saves a numbered PNG beside the executable, converting HDR to sRGB.

## Weapon remasters

Look at the revolver’s cylinder and grip, then the wood on the AK. I captured each pair in Anathema using the classic inventory and the same lighting.

| Original model | Remastered model · optional assets |
| --- | --- |
| [![Revolver in the classic inventory with the original model](docs/media/weapon-revolver-original.png)](docs/media/weapon-revolver-original.png) | [![Revolver in the classic inventory with the remastered model](docs/media/weapon-revolver-remastered.png)](docs/media/weapon-revolver-remastered.png) |
| [![AK assault rifle in the classic inventory with the original model](docs/media/weapon-ak-original.png)](docs/media/weapon-ak-original.png) | [![AK assault rifle in the classic inventory with the remastered model](docs/media/weapon-ak-remastered.png)](docs/media/weapon-ak-remastered.png) |
| [![Deagle .50 in the classic inventory with the original model](docs/media/weapon-deagle-original.png)](docs/media/weapon-deagle-original.png) | [![Deagle .50 in the classic inventory with the remastered model](docs/media/weapon-deagle-remastered.png)](docs/media/weapon-deagle-remastered.png) |

The executable does not include the remastered weapons, replacement textures or other optional assets shown here.

## Controls & mods

With modern controls enabled, the mouse orbits the camera while WASD moves 47 relative to your view. Press S to run toward the camera, even with a weapon drawn.

[![The equipment wheel in Anathema with the 9mm Pistol SD selected](docs/media/weapon-wheel.png)](docs/media/weapon-wheel.png)

- **Hold to aim.** Hold the right mouse button to raise a firearm and zoom in slightly. Left click fires. Disable this option to restore the right-click inventory.
- **Modern inventory.** Press Tab to slow time and open the equipment wheel. Point at an item or scroll to it, then click or press Enter to equip it. Press Esc to cancel.
- **Focus interactions.** Look at a nearby item or character to see what you can do. Hold Action and scroll to choose between prompts, then release to confirm.
- **Weapon sling.** Carry a second long gun on your back and switch between the two in your inventory. Finish with both to bring eligible weapons back to the shed.

## Cut content

The English game files contain thirteen recordings for the confession at Gontranno. The scene plays only eight. The Cut Content section lets you hear the full exchange and explore other discoveries, one at a time.

- **Restored confession.** Father Vittorio’s missing reply still had a subtitle. I transcribed the other four lines and extended the camera pan by about 33 seconds so the conversation can finish.
- **Diana’s training tips.** Diana can now explain why the laptop flashes and beeps. Two more unused recordings guide you through picking up equipment and trying it out.
- **Hidden Valley Gauntlet.** The game retains a shared title and numbered terrain sections across two maps. This reconstruction links Hidden Valley and At the Gates, carrying health, remaining saves and statistics into the second mission. You still load the second map, then see one results screen at the castle.
- **Kirov Park Meeting.** Two soldiers now supply their missing uniforms. Three bodyguards give you the suits they actually wear, using disguises already present in the mission.

## Frequently asked questions

### Which Hitman game do I need?

The English Steam edition of Hitman 2: Silent Assassin, released in 2002. HITMAN 2 from 2018 is a different game.

### Can I play with the original settings?

The advanced renderer starts off. Check Mods, Cut Content and Bug fixes before you play, since several changes start enabled. For the original camera, choose 4:3, a 67° field of view and a distance of 3 metres.

### Where are my saves?

The recompilation stores its own saves and settings in the `cache` folder beside the executable. Back up that folder before using Clear in the launcher. Clear deletes your saves and settings.

### What should I send if the game crashes?

Choose **Open crash folder**. Review the `.txt` report and `.dmp` memory dump with matching timestamps, as they may contain personal information. If you are comfortable sharing them, put both in one ZIP. If only the text report was saved, use that file. Choose [**Report on GitHub**](https://github.com/PanosK92/hitman_2_silent_assassin/issues/new?template=crash.yml), attach the report and describe the mission and what you did just before the crash. Nothing uploads automatically.

## Building from source

For a Windows x64 build you need the English Steam release (v1.02), Visual Studio 2026 with Desktop development with C++, CMake, the Windows SDK and the Vulkan SDK. Use Python 3.13 with Capstone 5.0.7 and Unicorn 2.1.4. You also need the patched SDL 3.4.18 development package in `.local/SDL3-3.4.18`. That package is a separate build dependency. Players only need the release executable and their Steam installation.

With Steam running, open PowerShell in this checkout and run the following commands.

```powershell
py -3.13 -m pip install capstone==5.0.7 unicorn==2.1.4
./tools/build.ps1
```

The preparation step reads your install and generates local inputs under `original/`. The build writes the executable to `../binaries/`. Keep the original files and generated translations private.

### Releases

[GitHub Actions](https://github.com/PanosK92/hitman_2_silent_assassin/actions/workflows/release.yml) builds pushes to `main`. The first release is `v1.0`. Each release increments the minor version unless you select a major increment when running the workflow manually. Use `[skip release]` in a documentation commit to skip publishing a build.

Maintainers can prepare the private archive with `py -3.13 tools/pack_ci_inputs.py`. Store its HTTPS download link in the repository secret `BUILD_INPUTS_URL`. The workflow checks the archive hash, builds the tagged version and tests the launcher in an empty folder. Only the executable and its SHA-256 checksum go on the release page.

## Legal notice

This unofficial project requires your own copy of Hitman 2: Silent Assassin. The original game, its levels, artwork and recordings are not included. IO Interactive developed the 2002 game and Eidos Interactive published it. This project is independent of both companies.
