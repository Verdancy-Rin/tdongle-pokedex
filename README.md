<p align="center">
  <img src="docs/images/banner.png" width="800" alt="Pokédex Stick for the LilyGo T-Dongle-S3 Plus">
</p>

<p align="center">
  <a href="https://github.com/Verdancy-Rin/tdongle-pokedex/releases/latest"><img src="https://img.shields.io/github/v/release/Verdancy-Rin/tdongle-pokedex?label=release" alt="Release"></a>
  <a href="https://github.com/Xinyuan-LilyGO/T-Dongle-S3"><img src="https://img.shields.io/badge/LilyGo-T--Dongle--S3%20Plus-E7352C?logo=espressif&amp;logoColor=white" alt="Board"></a>
  <a href="https://platformio.org"><img src="https://img.shields.io/badge/PlatformIO-Arduino-F5822A?logo=platformio&amp;logoColor=white" alt="PlatformIO"></a>
  <a href="https://github.com/PowerShell/PowerShell"><img src="https://img.shields.io/badge/PowerShell-7-5391FE?logo=powershell&amp;logoColor=white" alt="PowerShell"></a>
  <a href="https://pokeapi.co"><img src="https://img.shields.io/badge/data-Pok%C3%A9API-EF5350" alt="Data: PokéAPI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/Verdancy-Rin/tdongle-pokedex" alt="License"></a>
</p>

<p align="center">
  <img src="docs/images/hero.jpg" width="640" alt="The T-Dongle showing Cyndaquil in the National Dex">
</p>

A tiny Pokédex on a USB stick: firmware for the **LilyGo T-Dongle-S3 Plus**
(ESP32-S3, 0.96" 160×80 screen, one button, RGB LED, microSD).

- **Pokémon of the Day**: the same Pokémon on every dongle each day, with a
  chance of it being shiny
- **Who's That Pokémon?**: guess the silhouette, press to reveal
- **National Dex**: all 1,025 Pokémon with animated sprites, types and
  Pokédex entries
- **Shiny Dex**: every shiny you've found, kept on the dongle
- **Random**: a random Pokémon with every press
- Animated Gen V-style sprites, type-coloured LED, sleep mode and more

> The Pokémon data and artwork are **not** in this repo. You build them
> yourself from [PokéAPI](https://pokeapi.co) with the included script (see
> below).

## Screens

<table>
  <tr><td align="center"><img src="docs/images/pokemon-of-the-day.jpg" width="320" alt="Pokémon of the Day"><br><sub>Pokémon of the Day</sub></td><td align="center"><img src="docs/images/whos-that-pokemon.jpg" width="320" alt="Who's That Pokémon?"><br><sub>Who's That Pokémon?</sub></td></tr>
  <tr><td align="center"><img src="docs/images/national-dex.jpg" width="320" alt="National Dex"><br><sub>National Dex</sub></td><td align="center"><img src="docs/images/details.jpg" width="320" alt="Details page"><br><sub>Details page</sub></td></tr>
  <tr><td align="center"><img src="docs/images/shiny-dex.jpg" width="320" alt="Shiny Dex"><br><sub>Shiny Dex</sub></td><td align="center"><img src="docs/images/hold-menu.jpg" width="320" alt="Hold menu: let go to pick"><br><sub>Hold menu: let go to pick</sub></td></tr>
  <tr><td align="center"><img src="docs/images/settings.jpg" width="320" alt="Settings"><br><sub>Settings</sub></td><td></td></tr>
</table>

### Main menu

<table>
  <tr><td align="center"><img src="docs/images/menu-pokemon-of-the-day.jpg" width="240" alt="Pokémon of the Day"><br><sub>Pokémon of the Day</sub></td><td align="center"><img src="docs/images/menu-whos-that-pokemon.jpg" width="240" alt="Who's That Pokémon?"><br><sub>Who's That Pokémon?</sub></td><td align="center"><img src="docs/images/menu-national-dex.jpg" width="240" alt="National Dex"><br><sub>National Dex</sub></td></tr>
  <tr><td align="center"><img src="docs/images/menu-shiny-dex.jpg" width="240" alt="Shiny Dex"><br><sub>Shiny Dex</sub></td><td align="center"><img src="docs/images/menu-random.jpg" width="240" alt="Random"><br><sub>Random</sub></td><td align="center"><img src="docs/images/menu-settings.jpg" width="240" alt="Settings"><br><sub>Settings</sub></td></tr>
</table>

## What you need

- LilyGo T-Dongle-S3 **Plus**
- A microSD card (FAT32; 32 GB or smaller is easiest)
- A Windows PC with [VS Code](https://code.visualstudio.com/) +
  [PlatformIO](https://platformio.org/), and PowerShell 7 (`pwsh`)
- A 2.4 GHz Wi-Fi network (only for the date, see below)

## Setup

### 1. Build the data pack

```powershell
# Everything (about 1,025 Pokémon + shinies; takes a while the first time)
pwsh .\tools\Build-DataPack.ps1 -IncludeUnofficialAnimated

# Or a quick test with the original 151
pwsh .\tools\Build-DataPack.ps1 -Limit 151
```

Then copy the **contents** of `datapack\sd\` to the root of the microSD card,
so the card has a `\pokedex\` folder.

- Everything downloaded is cached in `datapack\cache\`, so re-running is quick
  and doesn't hit PokéAPI again. The script pauses between downloads and backs
  off if a server says it's busy.
- Sprites are the Gen V Black/White animated ones where they officially exist
  (#1–649). `-IncludeUnofficialAnimated` also uses the fan-made animated ones
  above that; otherwise later Pokémon use static sprites. `-Static` uses static
  sprites for everyone; `-NoShiny` skips shiny sprites.
- `datapack\` is git-ignored: it's Nintendo / Game Freak content, so never
  commit or publish it.

### 2. Add your Wi-Fi (for Pokémon of the Day)

1. Copy `include\secrets.example.h` to `include\secrets.h`.
2. Fill in your network name and password (2.4 GHz only).

The dongle only uses Wi-Fi to get the date: at start-up, once a night at about
4am, and to check whether new Pokémon have been added to PokéAPI. It switches
Wi-Fi off straight afterwards. `include/secrets.h` is git-ignored.

### 3. Upload the firmware

Open this folder in VS Code, plug the dongle in, and click **PlatformIO →
Upload**. If the upload can't find the dongle, unplug it, hold the button while
plugging it back in, and upload again.

Put the microSD card in the dongle (it goes inside the USB plug) and plug it in.

## How to use it

Everything works with one button:

| Gesture | What it does |
|---|---|
| **Press** | Next (menu item, Pokémon, new quiz…) |
| **Double press** | Previous |
| **Hold** | A bar at the bottom steps through options. **Let go** to pick the one showing. Every list ends with *Cancel*. |

### Main menu

- **Pokémon of the Day**: today's Pokémon. Press to flip to its details.
- **Who's That Pokémon?**: press to reveal, press again for a new one.
- **National Dex**: reopens where you left off. Hold for *Details*,
  *Jump to Gen…*, *Back to #001* or *Home*.
- **Shiny Dex**: the shinies you've found, with when and how.
- **Random**: every press is a new random Pokémon. Double press goes back.
- **Settings**: shiny odds and the LED (on/off). Double press moves between
  settings, single press changes the selected one, hold to save. Changed but unsaved
  values show in gold.

### Shinies

Pokémon of the Day and Who's That Pokémon? can turn up shiny. You'll see
"A shiny appeared!", sparkles around the sprite and a gold-twinkling LED. Each
dongle rolls its own luck, so two dongles show the same Pokémon of the Day but
not always the same shiny.

The default odds are **1 in 90** (roughly one shiny a season from the daily
Pokémon alone); Settings offers 1 in 32, 128, 512 or 4,096 (the games' odds).

The Shiny Dex is saved on the dongle and backed up to `shinydex.json` in the
root of the SD card. If the dongle's memory is ever wiped, it restores itself
from that file, so keep it if you swap cards.

### Status icons (top right of the menu)

| Icon | Meaning |
|---|---|
| Green bars | Date set via Wi-Fi (Wi-Fi is then switched off) |
| Amber bars | Connecting… |
| Red bars | Couldn't connect: check `secrets.h` and that the network is in range |
| Grey bars | Wi-Fi not set up |
| Gold dot | PokéAPI has new Pokémon: re-run the data pack script |

### Sleep

After 2 minutes without a press the screen and LED dim; after 10 minutes they
switch off. Any press wakes it (that press doesn't do anything else).

## Troubleshooting

- **"No SD card"**: reseat the card (FAT32) and replug the dongle.
- **"No data pack"**: the card needs a `\pokedex\` folder at its root. Copy the
  *contents* of `datapack\sd\`, not the `sd` folder itself.
- **Pokémon of the Day says it can't get the date**: check the menu's status
  icon and `include\secrets.h`, then re-upload.

## Credits and licence

- Code: © 2026 Verdancy-Rin, licensed under the
  [GNU General Public License v3.0 or later](LICENSE). If you share a modified
  version (including compiled firmware), share its source under the same
  licence. The licence covers this project's code only, not the Pokémon data
  and artwork it works with.
- `boards/dongles3-plus.json` is from LilyGo's
  [T-Dongle-S3](https://github.com/Xinyuan-LilyGO/T-Dongle-S3) repo (MIT).
- Data and sprites come from [PokéAPI](https://pokeapi.co) and its
  [sprites](https://github.com/PokeAPI/sprites) repo, downloaded by you at
  build time. The fan-made Black/White-style sprites above #649 are from the
  Smogon community.
- Pokémon and all related names and artwork are trademarks and © of Nintendo,
  Game Freak and The Pokémon Company. This is an unofficial fan project, not
  affiliated with or endorsed by them, and no Pokémon artwork or data is
  included in this repository.
