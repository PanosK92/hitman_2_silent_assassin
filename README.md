# Hitman 2: Silent Assassin · Native PC Recompilation

[![The view across the villa grounds at the start of Anathema in Sicily](docs/media/anathema-enhanced.png)](docs/media/anathema-enhanced.png)

**Return to Sicily in the 2002 stealth classic.** Run the original PC missions natively on 64-bit Windows and Linux. Switch lighting in real time, move independently of the camera and hear five missing lines from the confession at Gontranno.

[Project page](https://panoskarabelas.com/ports/hitman-2-silent-assassin/) · [GitHub Releases](https://github.com/PanosK92/hitman_2_silent_assassin/releases) · [Report a bug](https://github.com/PanosK92/hitman_2_silent_assassin/issues)

## Features

Most of these are options in the launcher, so you can mix the original game with the changes you like.

- **Modern display.** 4K, HDR, an adjustable field of view and sharp menus, text and cursor. [Widescreen support](#widescreen) extends to the artwork on loading screens and mission briefings, up to 21:9.
- **Advanced renderer.** Real-time shadows, volumetric light, path traced bounce light, motion blur, 3D grass and characters lit by the lamps around them.
- **Upscaling and frame generation.** DLSS, FSR and XeSS for higher frame rates and smoother motion.
- **Direct3D 12 and Vulkan.** Linux always uses Vulkan. On Windows, if Direct3D 12 fails as the game starts, the launcher tries again with Vulkan.
- **Controller support.** Play with a gamepad, including the menus and the equipment wheel.
- **Modern controls.** Free camera, raw mouse input, hold to aim, an equipment wheel and faster sneaking.
- **Fairer guards.** Guards investigate before they shoot, and Fair night vision stops them spotting you from nowhere in Hidden Valley and At the Gates.
- **Modern animations.** 47 plants his feet on slopes and carries bodies on his shoulder.
- **Remastered assets.** Optional packs replace weapons, scenery and textures.
- **Restored content.** The full confession, 47’s opening monologue, Diana’s training tips, the rosary and the poison syringe.
- **Uncensored.** The three Gurdwara missions as they were before version 1.02 edited them. The executable carries the files those missions need.
- **Sound.** EAX room effects and up to 64 sounds at once.
- **Bug fixes and cheats.** Sniper scope crash fixed, realistic bullet speed, less knockback, free flight, silent footsteps, unlimited ammunition and more.
- **Faster loading.** Textures load in parallel, and models and lighting prepare while you are in the main menu.
- **Launcher with updates.** Every setting in one window, with checked updates from GitHub and crash reports you choose to share.
- **Windows and Linux.** A native program for each, with the same launcher, saves and options.

## Play on Windows

You need Windows x64, Direct3D 12 or Vulkan and your own copy of the [English Steam edition of Hitman 2: Silent Assassin](https://store.steampowered.com/app/6850/).

1. **Install the original game.** Install Hitman 2: Silent Assassin in English through Steam. Keep Steam running and sign in with the account that owns the game.
2. **Open the recompilation.** [Download `hitman_2_silent_assassin_windows.exe`](https://github.com/PanosK92/hitman_2_silent_assassin/releases/latest/download/hitman_2_silent_assassin_windows.exe). Run it from its own writable folder, separate from the Steam installation.
3. **Check the game path and press Play.** The launcher looks for the Steam installation. If the path is blank, select `hitman2.exe` in the original game folder. Choose your settings and press Play.

One executable includes the launcher, runtime libraries, new main menu artwork and widescreen extensions. The optional weapon, scenery and texture packs are separate downloads. The launcher checks GitHub for updates. If you accept one, it verifies the SHA-256 checksum, installs the update and restarts.

### Optional downloads

Close the game and extract each ZIP beside the program. Each folder below should sit directly beside the executable. Enable the matching option in the launcher.

* [Textures (21 GB)](<https://www.dropbox.com/scl/fi/nb1chbyi345pq4864qn0l/hitman_2_textures.zip?rlkey=q4i7uneswxl8rf1sywjec5wft&dl=1>) · `textures/` · **Graphics → Load custom textures**
* [Weapons (826 MB)](<https://www.dropbox.com/scl/fi/85p3tektu8uuvj50o41ro/hitman_2_weapons.zip?rlkey=jmn4vvce4vr7u80gmtlhmm5wr&dl=1>) · `weapons/` · **Mods → Remastered weapons**
* [Props (53 MB)](<https://www.dropbox.com/scl/fi/ochlubulnyi60psgjeb21/hitman_2_props.zip?rlkey=h8u9dx9y8kmn4duuwoe9pjp30&dl=1>) · `props/` · **Mods → Remaster props**

### Shortcuts

| Key | Action |
| --- | --- |
| `Ctrl+G` | Switch renderers during play |
| `Ctrl+M` | Free the mouse pointer during play. Left click inside the game to resume without firing |
| `Tab` | Open the equipment wheel with Modern inventory enabled |
| `F10` | Save a numbered PNG beside the executable |
| `Alt+Enter` | Switch between the window and fullscreen |
| `Ctrl+N` | Start or stop free flight |
| `F8` | Finish the mission, with the Finish mission cheat enabled |

Menus leave the pointer free. On widescreen displays, the main menu buttons and their clickable areas move together. The game draws a sharper cursor and switches to raw mouse input for camera movement during play.

### Controller

**Controls → Controller** is on by default. Connect an SDL-compatible gamepad before launch or during play. The table uses Xbox button names and the default game bindings.

| Context | Controls |
| --- | --- |
| Menus | Move the pointer with either stick, press A to click and B to go back. |
| Movement | Move with the left stick and look with the right. Hold LB to run, B to sneak or the left stick button to crouch. |
| Actions | Press A to interact. Use D-pad up and down to select actions or adjust zoom. Press left or right to lean. |
| Weapons | Hold LT to aim with **Hold to aim** enabled. Use RT to fire or use an item, X to reload and Y to draw or holster. |
| Inventory | Press RB to open the inventory. With **Modern inventory** enabled, point with the right stick or cycle with the D-pad. A equips, B cancels and X drops the item. |
| View | Press the right stick button for first person, View for the map or Menu to pause. |

### Loading and video memory

You can use the main menu while the game prepares installed weapon and scenery models, the selected upscaler and lighting resources. If you start a mission immediately, its loading screen may take longer while those jobs finish.

The game decodes several textures at once and uploads them in batches. The first load builds a cache of compressed textures on supported hardware. When video memory runs low, the game uses smaller versions of replacement materials or keeps the original textures.

## Play on Linux

You need 64-bit Linux with glibc 2.35 or newer (Ubuntu 22.04 or later), a Vulkan driver, Python 3 and your own copy of the English Steam edition.

1. **Install the original game.** In Steam, open **Properties → Compatibility** for Hitman 2: Silent Assassin, choose a Proton version and install it in English. Proton is only needed so Steam downloads the files. Keep Steam running and signed in to the account that owns the game.
2. **Open the recompilation.** [Download `hitman_2_silent_assassin_linux`](https://github.com/PanosK92/hitman_2_silent_assassin/releases/latest/download/hitman_2_silent_assassin_linux) into its own writable folder. Then run `chmod +x hitman_2_silent_assassin_linux` and `./hitman_2_silent_assassin_linux`.
3. **Check the game path and press Play.** The launcher looks through your Steam libraries. If the path is blank, select `hitman2.exe` in the original game folder.

The Linux version is new. It has been tested on Ubuntu 22.04 with software rendering, not yet on a wide range of graphics cards or on Steam Deck. Please [report what you find](https://github.com/PanosK92/hitman_2_silent_assassin/issues).

DLSS, FSR, XeSS, frame generation and Aether GI need Direct3D 12, so the launcher greys them out on Linux. To try them, add the [Windows executable](https://github.com/PanosK92/hitman_2_silent_assassin/releases/latest/download/hitman_2_silent_assassin_windows.exe) to Steam as a non-Steam game and force a recent Proton version. That route is experimental.

## What runs under the hood?

The original Windows game ran on 32-bit x86 processors. I translated its instructions into C++ ahead of time and compiled them into a 64-bit executable. The original code still drives mission scripts, guard patrols and campaign progression.

A new platform layer handles rendering, sound and input through SDL3. The launcher lets you choose which changes to use. You can keep the original lighting and use the new controls, or switch on the advanced renderer and keep the original controls.

## Widescreen

**Choose 16:10, 16:9 or 21:9 in the launcher and the game adjusts automatically.** There’s no extra switch or texture pack to install. At 4:3 you see the original framing.

I used AI to extend both sides of all 20 loading pictures and the mission briefing background. The centre comes from your copy of the game. It fills the screen from top to bottom and keeps its proportions. Wider screens reveal more of the scene on either side.

- **Loading screens.** The artwork meets cleanly at the old 4:3 edges. The red progress bar fills inside its painted frame.
- **Mission briefings.** The briefing, objectives and Quit sit on the left. Additional Files and Continue sit on the right. Missions stays centred. The clickable areas move with the buttons.
- **Main menu.** The comparison shows the original 640 × 480 menu centred on a widescreen display alongside the new 16:9 layout. The redrawn logo and high-resolution portrait of 47 appear at every aspect ratio, with the original animated smoke.

[Drag the divider on the project page](https://panoskarabelas.com/ports/hitman-2-silent-assassin/#widescreen) or open any screenshot below at full size.

| Before | After |
| --- | --- |
| [![Anathema loading screen stretched to 21:9](docs/media/widescreen-loading-before.png)](docs/media/widescreen-loading-before.png) | [![Anathema loading screen with an extended desk at 21:9](docs/media/widescreen-loading-after.png)](docs/media/widescreen-loading-after.png) |
| [![St. Petersburg Stakeout briefing surrounded by black borders at 21:9](docs/media/widescreen-briefing-before.png)](docs/media/widescreen-briefing-before.png) | [![Full-height briefing with controls at the edges at 21:9](docs/media/widescreen-briefing-after.png)](docs/media/widescreen-briefing-after.png) |
| [![Original 4:3 menu with low-resolution textures and black bars on either side](docs/media/widescreen-menu-before.png)](docs/media/widescreen-menu-before.png) | [![Widescreen 16:9 menu with the redrawn logo and portrait at 2560 × 1440](docs/media/widescreen-menu-after.png)](docs/media/widescreen-menu-after.png) |

## Graphics

Press Ctrl+G to switch renderers during play. The enhanced view also uses optional assets for the cypress trees and terrain. The launcher controls these separately through Remaster props and Load custom textures.

| Graphics off | Graphics on |
| --- | --- |
| [![Anathema with graphics options off](docs/media/anathema-original.png)](docs/media/anathema-original.png) | [![Anathema with graphics options on](docs/media/anathema-enhanced.png)](docs/media/anathema-enhanced.png) |

Both shots were taken in 4K with a 90° field of view and the camera 3 metres behind 47. [Drag the divider on the project page](https://panoskarabelas.com/ports/hitman-2-silent-assassin/#comparison-01) or open either screenshot at full size.

- **Advanced renderer.** The master switch enables deferred shading, per-pixel motion vectors and compressed texture caching. It also breaks up repeating texture patterns. Compatible material maps add physically based shading and parallax.
- **Terrain.** Grass adds individual blades to grassy surfaces. Tessellation smooths the outline of selected cliffs in Sicily.
- **Light and shadow.** Real-time shadows follow moving objects. Enable volumetric lighting to see shafts of sunlight between the cypress trees. Aether GI adds bounced light on Direct3D 12 GPUs with DXR 1.1. Ambient occlusion darkens corners and places where surfaces meet. Screen-space shadows add fine contact shadows.
- **Upscaling.** Choose DLSS, FSR or XeSS on supported Direct3D 12 hardware. Modes range from native antialiasing to Ultra Performance. Unsupported selections fall back to native resolution.
- **Frame generation.** Show extra pictures between the drawn ones, made by the upscaler you chose. DLSS reaches 6× on RTX 50 cards and 2× on RTX 40. XeSS reaches 4× on Intel GPUs and 2× on others. FSR offers 2×. Auto picks a multiplier that fills your monitor's refresh rate. It needs Direct3D 12 and the advanced renderer. DLSS also needs Hardware-accelerated GPU scheduling in Windows. Motion looks smoother, but controls do not respond faster.
- **Motion blur.** Moving objects and camera pans blur independently. The HUD and menus stay sharp.
- **Display and text.** Choose the original 4:3 view or switch to 16:10, 16:9 or 21:9. HD fonts redraw menu text, subtitles and the HUD at high resolution. F10 saves a numbered PNG beside the executable, converting HDR to sRGB.
- **Window and frame rate.** Play in a window, borderless or fullscreen, with VSync, an FPS limit and gamma control. Skip intros goes straight to the main menu.
- **Camera and detail.** Set the field of view from 50° to 120° and the camera distance from 1.5 to 10 metres. You can also adjust draw distance, object detail, texture filtering, weather and blood.

## Sound

EAX room effects add echo that fits the room and muffle sounds behind walls. Up to 64 sounds can play at once, compared with 16 in the original. Effects, music and speech have separate volumes.

## Weapon remasters

Look at the revolver’s cylinder and grip, then the wood on the AK. I captured each pair in Anathema using the classic inventory and the same lighting.

| Original model | Remastered model · optional assets |
| --- | --- |
| [![Revolver in the classic inventory with the original model](docs/media/weapon-revolver-original.png)](docs/media/weapon-revolver-original.png) | [![Revolver in the classic inventory with the remastered model](docs/media/weapon-revolver-remastered.png)](docs/media/weapon-revolver-remastered.png) |
| [![AK assault rifle in the classic inventory with the original model](docs/media/weapon-ak-original.png)](docs/media/weapon-ak-original.png) | [![AK assault rifle in the classic inventory with the remastered model](docs/media/weapon-ak-remastered.png)](docs/media/weapon-ak-remastered.png) |
| [![Deagle .50 in the classic inventory with the original model](docs/media/weapon-deagle-original.png)](docs/media/weapon-deagle-original.png) | [![Deagle .50 in the classic inventory with the remastered model](docs/media/weapon-deagle-remastered.png)](docs/media/weapon-deagle-remastered.png) |

Enable **Mods → Remastered weapons** to use installed models. The pre-mission loadout screen now preserves the wood and metal detail on these models in both SDR and HDR. Weapons without a replacement keep their original models.

## Controls & mods

With modern controls enabled, the mouse orbits the camera while WASD moves 47 relative to your view. Press S to run toward the camera, even with a weapon drawn.

[![The equipment wheel in Anathema with the 9mm Pistol SD selected](docs/media/weapon-wheel.png)](docs/media/weapon-wheel.png)

- **Hold to aim.** Hold the right mouse button to raise a firearm and zoom in slightly. Left click fires. Disable this option to restore the right-click inventory.
- **Modern sneaking.** Move 80% faster while sneaking or crouching. The transition into a lower stance is gradual, and pressing Run while sneaking keeps your footsteps quiet.
- **Restrained guard response.** Walk past a guard unarmed and he may investigate before opening fire. Threats, lingering in a restricted area and existing alerts can still provoke an attack.
- **Fair night vision.** In the original Hidden Valley and At the Gates, guards seem to spot you from nowhere. Their scripts give most of them up to 25 times normal night vision, and some can see 100 metres, so hiding in the dark does nothing. Some players found that unfair. This mod, on by default, gives them the same eyesight as guards in other missions, up to 50 metres. Turn it off for the original challenge. Restart the game after changing it.
- **Shoulder carry.** Use Drag Body to lift someone onto 47’s shoulder and move at walking speed. Choose Drop Body to put them down.
- **Modern inventory.** Press Tab to slow time and open the equipment wheel. Point at an item or scroll to it, then click or press Enter to equip it. Press Esc to cancel.
- **Modern animations.** Stand sideways on the slope at the start of Anathema. The uphill foot sits higher and 47 bends his knees to keep his balance. Inverse kinematics adjusts his legs and hips as he moves, leaving collision and movement speed unchanged. This option starts enabled under **Mods**. Restart the game after changing it.
- **Focus interactions.** Look at a nearby item or character to see what you can do. Hold Action and scroll to choose between prompts, then release to confirm.
- **Weapon sling.** Carry a second long gun on your back and switch between the two in your inventory. Finish with both to bring eligible weapons back to the shed.
- **Hit effects.** With Blood enabled, Dismemberment allows direct hits from certain weapons to sever a hand or lower leg on compatible models. With the advanced renderer, you can also enable Persistent hit decals to keep marks on moving characters.

## Cut content

The original inventory files still have a name and description for a rosary. Turn on **Cut Content → Rosary beads** and 47 uses it in place of the fibre wire. The beads and cross follow his hands throughout the animation. The model is built in and works with **Remastered weapons** off.

[![47 raises the rosary between his gloved hands behind a guard in Kuala Lumpur.](docs/media/rosary.png)](docs/media/rosary.png)

- **Restored confession.** The English game files contain thirteen recordings for the confession at Gontranno. The scene plays only eight. Father Vittorio’s missing reply still had a subtitle. I transcribed the other four lines and extended the camera pan by about 33 seconds so the conversation can finish.
- **Diana’s training tips.** Diana can now explain why the laptop flashes and beeps. Two more unused recordings guide you through picking up equipment and trying it out.
- **Opening monologue.** An unused recording and subtitle place a line from 47 in the opening scene. I chose a moment for it at the end of his prayer because the original cue is missing.
- **Poison syringe.** The syringe’s name also survived in the inventory files. It uses the game’s unused injection animations. Its model comes with the optional weapons pack.
- **Hidden Valley Gauntlet.** The game retains a shared title and numbered terrain sections across two maps. This reconstruction links Hidden Valley and At the Gates, carrying health, remaining saves and statistics into the second mission. You still load the second map, then see one results screen at the castle.
- **Kirov Park Meeting.** Two soldiers now supply their missing uniforms. Three bodyguards give you the suits they actually wear, using disguises already present in the mission.
- **Uncensored.** Steam's version 1.02 edits the three Gurdwara missions. This brings back the original scenes: five female cult members, gurdwara in the briefing, the Kali lines and a muted slur in Temple City Ambush; three bottles, a guard's line and the original posters and boxes in The Death of Hannelore; and the Hindu carvings, posters, PharmaShiva boxes and two spoken lines in Terminal Hospitality. Only those three missions change. A save made inside one keeps the version it was made in.

## Bug fixes and cheats

Both bullet fixes start enabled. Cheats start off and can be switched on individually during play.

- **Bullet physics.** Realistic bullet speed makes projectiles travel faster according to the weapon. Reduce bullet knockback keeps bodies closer to where they fell without changing damage or explosions.
- **Explore the map.** Press Ctrl+N to fly through walls. Use WASD to move, Space to rise, Ctrl to descend and Shift to speed up. Return to open ground before switching it off.
- **Test a route.** Try silent footsteps, double speed or guards who ignore you. Scripted events can still happen. You can also grant weapons, prevent damage, keep unlimited ammunition or skip reloading.
- **Finish mission.** With this cheat enabled, F8 completes a mission with your current statistics and saves campaign progress. It excludes training and the sanctuary hub.

### Always fixed

These fixes need no option.

- **Sniper scope.** Firing and switching views through the scope no longer crashes the game.
- **Mission loadout.** Weapons no longer flicker, lose parts or look washed out on the pre-mission screen.
- **Menu pointer.** The pointer reaches every button at any mouse speed, and clicks land where it points.
- **Widescreen menus.** The gun smoke in the main menu is no longer cut off at its edge.
- **Shadows.** The original game only draws the rooms you can see, so sunlight leaked through roofs and walls that were out of view. With real-time shadows, solid geometry across the whole level now casts its shadow. This was easy to see in St. Petersburg.
- **Character lighting.** With the advanced renderer, characters are lit by the lamps the original game picks for them. This removes the false shine on heads, the thin lines of sunlight on faces indoors and the glare on dark clothing.
- **Startup errors.** Windows and driver messages in other languages now appear correctly in the launcher.

## Frequently asked questions

### Which Hitman game do I need?

You need version 1.02 of the English Steam edition of Hitman 2: Silent Assassin, released in 2002. HITMAN 2 from 2018 is a different game. A downgraded copy will not start. Keep 1.02 installed and use the Uncensored option for the original Gurdwara missions.

### Can I play with the original settings?

The advanced renderer starts off. Check Mods, Cut Content and Bug fixes before you play, since several changes start enabled. For the original camera, choose 4:3, a 67° field of view and a distance of 3 metres.

### Where are my saves?

The recompilation stores its own saves and settings in the `cache` folder beside the executable. Back up that folder before using Clear in the launcher. Clear deletes your saves and settings.

### What should I send if the game crashes?

Choose **Open crash folder**. Review the `.txt` report and `.dmp` memory dump with matching timestamps, as they may contain personal information. If you are comfortable sharing them, put both in one ZIP. If only the text report was saved, use that file. Choose [**Report on GitHub**](https://github.com/PanosK92/hitman_2_silent_assassin/issues/new?template=crash.yml), attach the report and describe the mission and what you did just before the crash. Nothing uploads automatically.

## Building from source

To compile the Windows x64 version, install the English Steam release (v1.02) and keep Steam running.

1. Install Visual Studio 2026 with **Desktop development with C++**, the x86 and x64 MSVC tools and the Windows SDK. Install CMake with Visual Studio 2026 support, the Vulkan SDK and Python 3.13. Make sure `cmake`, `python` and `py` are on your PATH.
2. Clone this repository. Extract the [SDL 3.4.18 development package for Visual C++](https://github.com/libsdl-org/SDL/releases/tag/release-3.4.18) under `.local/` in the checkout. Check that `.local/SDL3-3.4.18/lib/x64/SDL3.dll` exists.
3. Open PowerShell at the repository root and run these commands.

```powershell
py -3.13 -m pip install capstone==5.0.7 unicorn==2.1.4
./tools/build_sdl.ps1
./tools/build.ps1
```

The first script builds and installs the patched SDL library in the development package. The second prepares local inputs from your Steam installation under `original/` and builds `../binaries/hitman_2_silent_assassin.exe`. For subsequent builds, run `./tools/build.ps1` alone. Keep the original files and generated translations private.

### Linux

On Ubuntu 22.04 or later, install GCC 13, CMake 3.24 or later, Ninja, Python 3 with `capstone==5.0.7`, and the development packages listed in the [release workflow](.github/workflows/release.yml). Unpack the [DirectX Shader Compiler](https://github.com/microsoft/DirectXShaderCompiler/releases/tag/v1.8.2505.1) for Linux under `.local/dxc-linux`. The translator needs the same files under `original/` as the Windows build. `tools/prepare.py` makes them and also needs `unicorn==2.1.4`.

```bash
python3 tools/prepare.py
bash tools/build_sdl_linux.sh
CC=gcc-13 CXX=g++-13 cmake -S . -B .local/build-linux -G Ninja
cmake --build .local/build-linux
```

### Releases

[GitHub Actions](https://github.com/PanosK92/hitman_2_silent_assassin/actions/workflows/release.yml) builds pushes to `main`. The first release is `v1.0`. Each release increments the minor version unless you select a major increment when running the workflow manually. Use `[skip release]` in a documentation commit to skip publishing a build.

Maintainers can prepare the private archive with `py -3.13 tools/pack_ci_inputs.py`. Store its HTTPS download link in the repository secret `BUILD_INPUTS_URL`. The workflow checks the archive hash, builds the tagged version and tests the launcher in an empty folder. Only the Windows and Linux programs and their SHA-256 checksums go on the release page.

## Legal notice

This unofficial project requires your own copy of Hitman 2: Silent Assassin. The executable carries the original Gurdwara restoration files. The rest of the original game is not included. IO Interactive developed the 2002 game and Eidos Interactive published it. This project is independent of both companies.
