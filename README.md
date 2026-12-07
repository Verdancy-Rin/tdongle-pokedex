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
