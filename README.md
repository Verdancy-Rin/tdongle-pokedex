# tdongle-pokedex
Lilygo T-Dongle S3 Plus - Pokédex

## Building the SD card data pack

The Pokémon data and sprites come from [PokéAPI](https://pokeapi.co) and are
built on your PC, not on the dongle. They're Nintendo / Game Freak content, so
they are **not** included in this repo; you build them yourself:

```powershell
# Quick test with the original 151
.\tools\Build-DataPack.ps1 -Limit 151

# Everything
.\tools\Build-DataPack.ps1

# Static sprites only (no animation)
.\tools\Build-DataPack.ps1 -Static
```

Sprites are the Gen V Black/White animated ones where they officially exist
(#1-649), otherwise the static default sprite. Type icons are PokéAPI's
Gen IX "Champions" set. Everything is decoded on the PC into raw RGB565 frames,
so the dongle never has to decode GIFs or PNGs.

Then copy the **contents** of `datapack\sd\` to the root of the microSD card,
so the card has a `\pokedex\` folder. Downloads are cached in
`datapack\cache\`, so re-running is quick.

Works in Windows PowerShell 5.1 and PowerShell 7 (Windows).

## Wi-Fi (for Pokémon of the Day)

Pokémon of the Day needs today's date, so the dongle joins Wi-Fi briefly at
start-up, gets the time, then switches Wi-Fi off.

1. Copy `include\secrets.example.h` to `include\secrets.h`.
2. Put your network name and password in it (2.4 GHz networks only).
3. Upload the firmware again.

`include/secrets.h` is git-ignored, so it never gets committed.

## Shinies

Pokémon of the Day and Who's That Pokémon? can turn up shiny. The odds are
set on the dongle under **Settings** (default 1 in 90, roughly one a season
from the daily Pokémon). Every shiny you find goes into the **Shiny Dex**,
which is saved on the dongle and backed up to `shinydex.json` in the root of
the SD card. Keep that file if you swap cards.
