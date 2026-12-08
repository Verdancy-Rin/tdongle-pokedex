# tdongle-pokedex - data pack builder
# Copyright (C) 2026 Verdancy-Rin
# SPDX-License-Identifier: GPL-3.0-or-later
# Licensed under the GNU GPL v3 or later; see the LICENSE file. The Pokémon
# data and artwork this script downloads are (c) Nintendo, Game Freak and
# The Pokémon Company, and are not covered by this licence.

<#
.SYNOPSIS
    Builds the tdongle-pokedex SD card data pack from PokéAPI.

.DESCRIPTION
    Downloads each Pokémon's details and sprite from PokéAPI, plus the type
    icons, then writes a data pack the T-Dongle can read straight off the
    microSD card:

        datapack\sd\pokedex\
            manifest.json            pack info (format, counts, pack hash)
            checksums.sha256         one SHA-256 line per file
            data\0025.json           name, genus, types, height, weight, flavour text
            sprites\0025.bin         sprite (animated or static), RGB565
            sprites\shiny\0025.bin   shiny sprite, same format
            types\types.json         type id -> name, icon files
            types\symbol\13.bin      round type symbol (Gen IX "Champions" set)
            types\badge\13.bin       type name badge (Gen IX "Champions" set)

    Copy the CONTENTS of datapack\sd\ to the root of the SD card, so the card
    ends up with a \pokedex\ folder.

    Sprites: Gen V Black/White animated GIFs where they exist officially
    (#1-649), otherwise the default static front sprite. All frames are
    decoded here on the PC, so the dongle never has to decode a GIF or PNG.

    Raw API responses and images are cached in datapack\cache\, so re-runs are
    fast and don't hammer PokéAPI. Delete that folder to force a fresh download.

    The pack is built in pokedex.tmp\ and only swapped in at the end, so a
    failed run never leaves you with a half-written pack.

    .bin image format (all little-endian):
        uint16 width, uint16 height, uint16 frame_count, uint16 reserved (0)
        then for each frame:
            uint16 delay_ms (0 for static images)
            width*height uint16 RGB565 pixels, row by row
        Transparent pixels are 0xF81F (magenta); real pixels that would collide
        with it are nudged to 0xF81E.

    Everything this produces is Nintendo / Game Freak artwork and text, so the
    datapack\ folder is git-ignored. Never commit or publish it.

.PARAMETER Limit
    Only build the first N Pokémon (e.g. 151). 0 = all of them.

.PARAMETER Static
    Skip the animated sprites and use static front sprites for everyone.

.PARAMETER IncludeUnofficialAnimated
    Also use Black/White-style animated sprites above #649 where PokéAPI has
    them. PokéAPI notes those are fan-made (Smogon), not official.

.PARAMETER NoShiny
    Skip the shiny sprites (smaller, quicker pack; the dongle's shiny
    features then show the normal sprite).

.PARAMETER MaxSpriteSize
    Largest width/height of a Pokémon sprite in pixels. Default 78 fits the
    left half (80x80) of the 160x80 screen with a 1 px margin. Sprites are
    never enlarged (true relative sizes); only ones bigger than this shrink.

.PARAMETER TypeSymbolSize
    Largest width/height of the round type symbols. Default 20.

.PARAMETER TypeBadgeWidth / TypeBadgeHeight
    Box the type name badges are scaled to fit. Default 76x18.

.PARAMETER RequestDelayMs
    Pause between network requests (not cache hits), to be polite to PokéAPI
    and GitHub. Cache hits don't wait, so re-runs stay fast.

.PARAMETER MaxRateLimitWaits
    If a server says "too many requests" (HTTP 429), the script waits and
    retries the same file, up to this many times in a row, before stopping.
    Everything already downloaded stays cached, so just run it again later.

.EXAMPLE
    .\tools\Build-DataPack.ps1 -Limit 151

.EXAMPLE
    .\tools\Build-DataPack.ps1
#>
[CmdletBinding()]
param(
    [int]$Limit = 0,
    [switch]$Static,
    [switch]$IncludeUnofficialAnimated,
    [switch]$NoShiny,
    [int]$MaxSpriteSize = 78,
    [int]$TypeSymbolSize = 20,
    [int]$TypeBadgeWidth = 76,
    [int]$TypeBadgeHeight = 18,
    [int]$RequestDelayMs = 100,
    [int]$MaxRateLimitWaits = 5,
    [string]$OutputRoot = (Join-Path (Split-Path -Parent $PSScriptRoot) 'datapack')
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

# On any error, show exactly which line failed before stopping
trap {
    Write-Host "`nError: $($_.Exception.Message)" -ForegroundColor Red
    Write-Host $_.InvocationInfo.PositionMessage -ForegroundColor Red
    break
}

$ApiBase          = 'https://pokeapi.co/api/v2'
$SpritesBase      = 'https://raw.githubusercontent.com/PokeAPI/sprites/refs/heads/master/sprites'
$TypeIconSet      = 'generation-ix/champions'
$LastOfficialBW   = 649     # Black/White animated sprites above this are fan-made
$FormatVersion    = 1
$TransparentKey   = 0xF81F
$AlphaThreshold   = 128     # pixels below this alpha count as transparent

# ---------------------------------------------------------------------------
# Setup
# ---------------------------------------------------------------------------

# Windows PowerShell 5.1 defaults to old TLS versions
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Net.Http

# Pixel crunching in C# (pure byte arrays, so no assembly references needed).
# Doing this in a PowerShell loop would take a very long time for ~100k frames.
if (-not ('TDongleSpriteTools2' -as [type])) {
    Add-Type -TypeDefinition @'
public static class TDongleSpriteTools2
{
    // Bounding box {x, y, w, h} of pixels with alpha >= threshold, or null if none.
    // Input is 32bpp ARGB as laid out in memory: B, G, R, A per pixel.
    public static int[] AlphaBounds(byte[] bgra, int width, int height, int stride, int threshold)
    {
        int minX = width, minY = height, maxX = -1, maxY = -1;
        for (int y = 0; y < height; y++)
        {
            int row = y * stride;
            for (int x = 0; x < width; x++)
            {
                if (bgra[row + x * 4 + 3] >= threshold)
                {
                    if (x < minX) minX = x;
                    if (x > maxX) maxX = x;
                    if (y < minY) minY = y;
                    if (y > maxY) maxY = y;
                }
            }
        }
        if (maxX < 0) return null;
        return new int[] { minX, minY, maxX - minX + 1, maxY - minY + 1 };
    }

    // One frame of RGB565 pixels, little-endian, row-major.
    public static byte[] ToRgb565(byte[] bgra, int width, int height, int stride, int threshold, int key)
    {
        byte[] output = new byte[width * height * 2];
        int o = 0;
        for (int y = 0; y < height; y++)
        {
            int row = y * stride;
            for (int x = 0; x < width; x++)
            {
                int i = row + x * 4;
                int value;
                if (bgra[i + 3] < threshold)
                {
                    value = key;
                }
                else
                {
                    int b = bgra[i], g = bgra[i + 1], r = bgra[i + 2];
                    value = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
                    if (value == key) value = key - 1;
                }
                output[o++] = (byte)(value & 0xFF);
                output[o++] = (byte)(value >> 8);
            }
        }
        return output;
    }
}
'@
}

$Http = New-Object System.Net.Http.HttpClient
$Http.Timeout = [TimeSpan]::FromSeconds(30)
$Http.DefaultRequestHeaders.UserAgent.ParseAdd('tdongle-pokedex-datapack/1.0')

$Utf8NoBom = New-Object System.Text.UTF8Encoding $false

$CacheApi   = Join-Path $OutputRoot 'cache\api'
$CacheImg   = Join-Path $OutputRoot 'cache\img'
$SdRoot     = Join-Path $OutputRoot 'sd'
$PackFinal  = Join-Path $SdRoot 'pokedex'
$PackTemp   = Join-Path $SdRoot 'pokedex.tmp'

foreach ($dir in @($CacheApi, $CacheImg, $SdRoot)) {
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
}
if (Test-Path $PackTemp) { Remove-Item -Recurse -Force $PackTemp }
foreach ($sub in @('data', 'sprites', 'sprites\shiny', 'types\symbol', 'types\badge')) {
    New-Item -ItemType Directory -Force -Path (Join-Path $PackTemp $sub) | Out-Null
}

# ---------------------------------------------------------------------------
# Helpers: downloads
# ---------------------------------------------------------------------------

# Downloads a URL to a file (via a temp file, so the cache never holds half a
# download). Returns $true if the file is available, $false if the server says
# it doesn't exist (404). Both outcomes are cached.
function Save-Url {
    param([string]$Url, [string]$Path)

    if (Test-Path $Path) { return $true }
    $missingMarker = "$Path.missing"
    if (Test-Path $missingMarker) { return $false }

    $attempt = 0
    $rateLimitWaits = 0
    while ($true) {
        $attempt++
        try {
            $response = $Http.GetAsync($Url).GetAwaiter().GetResult()
            try {
                if ($response.StatusCode -eq [Net.HttpStatusCode]::NotFound) {
                    [IO.File]::WriteAllText($missingMarker, $Url)
                    if ($RequestDelayMs -gt 0) { Start-Sleep -Milliseconds $RequestDelayMs }
                    return $false
                }

                # Rate limited (GitHub's raw file server can do this to anonymous
                # downloads): wait as long as the server asks, or back off, then
                # try the same file again. Doesn't count as a failed attempt.
                $code = [int]$response.StatusCode
                if ($code -eq 429 -or $code -eq 403) {
                    $rateLimitWaits++
                    if ($rateLimitWaits -gt $MaxRateLimitWaits) {
                        throw "Still rate limited after $MaxRateLimitWaits waits. Everything downloaded so far is cached: run the script again later and it carries on."
                    }
                    $wait = 60 * $rateLimitWaits
                    $retryAfter = $response.Headers.RetryAfter
                    if ($null -ne $retryAfter -and $null -ne $retryAfter.Delta) {
                        # PowerShell unwraps Nullable<TimeSpan>, so no .Value here
                        $wait = [Math]::Max(5, [int]$retryAfter.Delta.TotalSeconds)
                    }
                    Write-Host ("  Rate limited by {0} (HTTP {1}); waiting {2}s..." -f ([Uri]$Url).Host, $code, $wait) -ForegroundColor Yellow
                    Start-Sleep -Seconds $wait
                    $attempt--
                    continue
                }
                [void]$response.EnsureSuccessStatusCode()
                $bytes = $response.Content.ReadAsByteArrayAsync().GetAwaiter().GetResult()
                $tmp = "$Path.part"
                [IO.File]::WriteAllBytes($tmp, $bytes)
                Move-Item -Force $tmp $Path
                if ($RequestDelayMs -gt 0) { Start-Sleep -Milliseconds $RequestDelayMs }
                return $true
            }
            finally { $response.Dispose() }
        }
        catch {
            if ($rateLimitWaits -gt $MaxRateLimitWaits) { throw }
            if ($attempt -ge 3) { throw "Failed to download $Url : $($_.Exception.Message)" }
            Start-Sleep -Seconds (2 * $attempt)
        }
    }
}

function Get-ApiJson {
    param([string]$RelativeUrl, [string]$CacheName)

    $path = Join-Path $CacheApi $CacheName
    if (-not (Save-Url -Url "$ApiBase/$RelativeUrl" -Path $path)) {
        throw "PokéAPI has no $RelativeUrl"
    }
    return ([IO.File]::ReadAllText($path, $Utf8NoBom) | ConvertFrom-Json)
}

# Safely walks a property path on JSON objects; returns $null if any step is missing.
function Get-JsonPath {
    param($Object, [string[]]$Path)

    $current = $Object
    foreach ($name in $Path) {
        if ($null -eq $current) { return $null }
        $prop = $current.PSObject.Properties[$name]
        if ($null -eq $prop) { return $null }
        $current = $prop.Value
    }
    return $current
}

# ---------------------------------------------------------------------------
# Helpers: text
# ---------------------------------------------------------------------------

# The TFT fonts are plain ASCII, so fold "Flabébé" -> "Flabebe", "Nidoran♀" -> "Nidoran F", etc.
function ConvertTo-Ascii {
    param([string]$Text)

    if ([string]::IsNullOrEmpty($Text)) { return $Text }

    $t = $Text.Replace([string][char]0x2640, ' F').Replace([string][char]0x2642, ' M')   # female / male signs
    $t = $t.Replace([string][char]0x2019, "'").Replace([string][char]0x2018, "'")         # curly single quotes
    $t = $t.Replace([string][char]0x201C, '"').Replace([string][char]0x201D, '"')         # curly double quotes
    $t = $t.Replace([string][char]0x2014, '-').Replace([string][char]0x2013, '-')         # em / en dash
    $t = $t.Replace([string][char]0x00AD, '')                                             # soft hyphen

    $decomposed = $t.Normalize([Text.NormalizationForm]::FormD)
    $sb = New-Object System.Text.StringBuilder
    foreach ($ch in $decomposed.ToCharArray()) {
        $cat = [Globalization.CharUnicodeInfo]::GetUnicodeCategory($ch)
        if ($cat -eq [Globalization.UnicodeCategory]::NonSpacingMark) { continue }
        if ([int]$ch -lt 128) { [void]$sb.Append($ch) }
    }
    return $sb.ToString()
}

function Get-English {
    param($Entries, [string]$Property)

    $english = @($Entries | Where-Object { $_.language.name -eq 'en' })
    if ($english.Count -eq 0) { return $null }
    return $english[-1].$Property   # latest English entry
}

function Clean-FlavourText {
    param([string]$Text)

    if ([string]::IsNullOrEmpty($Text)) { return $null }
    $t = $Text -replace '[\f\n\r\t]', ' '
    $t = ConvertTo-Ascii $t
    return ($t -replace '\s+', ' ').Trim()
}

function Get-IdFromUrl {
    param([string]$Url)
    return [int](($Url.TrimEnd('/') -split '/')[-1])
}

# ---------------------------------------------------------------------------
# Helpers: images
# ---------------------------------------------------------------------------

function Get-BitmapBytes {
    param([System.Drawing.Bitmap]$Bitmap)

    $rect = New-Object System.Drawing.Rectangle 0, 0, $Bitmap.Width, $Bitmap.Height
    $data = $Bitmap.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly,
                             [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    try {
        $stride = [Math]::Abs($data.Stride)
        $bytes = New-Object byte[] ($stride * $Bitmap.Height)
        [Runtime.InteropServices.Marshal]::Copy($data.Scan0, $bytes, 0, $bytes.Length)
        return @{ Bytes = $bytes; Stride = $stride }
    }
    finally { $Bitmap.UnlockBits($data) }
}

# Reads a PNG or (animated) GIF into a list of full-size 32bpp ARGB frames plus
# per-frame delays in milliseconds (0 for a still image).
function Read-ImageFrames {
    param([string]$Path)

    $image = [System.Drawing.Image]::FromFile($Path)
    try {
        $frames = New-Object 'System.Collections.Generic.List[System.Drawing.Bitmap]'
        $delays = New-Object 'System.Collections.Generic.List[int]'

        $count = 1
        $dimension = $null
        if ($image.FrameDimensionsList.Length -gt 0) {
            $dimension = New-Object System.Drawing.Imaging.FrameDimension $image.FrameDimensionsList[0]
            $count = $image.GetFrameCount($dimension)
        }

        $delayBytes = $null
        if ($count -gt 1 -and ($image.PropertyIdList -contains 0x5100)) {
            $delayBytes = $image.GetPropertyItem(0x5100).Value   # 4 bytes per frame, in 1/100 s
        }

        for ($i = 0; $i -lt $count; $i++) {
            if ($count -gt 1) { [void]$image.SelectActiveFrame($dimension, $i) }

            $frame = New-Object System.Drawing.Bitmap $image.Width, $image.Height, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
            $g = [System.Drawing.Graphics]::FromImage($frame)
            $g.Clear([System.Drawing.Color]::Transparent)
            $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::NearestNeighbor
            $g.PixelOffsetMode   = [System.Drawing.Drawing2D.PixelOffsetMode]::Half
            $g.DrawImage($image, 0, 0, $image.Width, $image.Height)
            $g.Dispose()
            $frames.Add($frame)

            $delayMs = 0
            if ($count -gt 1) {
                $centiseconds = 10
                if ($null -ne $delayBytes -and $delayBytes.Length -ge ($i * 4 + 4)) {
                    $centiseconds = [BitConverter]::ToInt32($delayBytes, $i * 4)
                }
                if ($centiseconds -le 1) { $centiseconds = 10 }   # same rule browsers use
                $delayMs = [Math]::Min($centiseconds * 10, 65535)
            }
            $delays.Add($delayMs)
        }
        return @{ Frames = $frames; Delays = $delays }
    }
    finally { $image.Dispose() }
}

# Crops the transparent border (one box shared by all frames, so animations
# don't wobble), shrinks it only if it's bigger than MaxWidth x MaxHeight, and
# writes the .bin.
# Returns @{Width; Height; Frames}, or $null if the image is fully transparent.
function Write-ImageBin {
    param($Frames, $Delays, [string]$BinPath, [int]$MaxWidth, [int]$MaxHeight)

    $minX = [int]::MaxValue; $minY = [int]::MaxValue; $maxX = -1; $maxY = -1
    foreach ($frame in $Frames) {
        $raw = Get-BitmapBytes $frame
        $b = [TDongleSpriteTools2]::AlphaBounds($raw.Bytes, $frame.Width, $frame.Height, $raw.Stride, $AlphaThreshold)
        if ($null -eq $b) { continue }
        $minX = [Math]::Min($minX, $b[0]);              $minY = [Math]::Min($minY, $b[1])
        $maxX = [Math]::Max($maxX, $b[0] + $b[2] - 1);  $maxY = [Math]::Max($maxY, $b[1] + $b[3] - 1)
    }
    if ($maxX -lt 0) { return $null }

    $cropW = $maxX - $minX + 1
    $cropH = $maxY - $minY + 1
    # [double] matters: PowerShell's int/int gives an Int32 when it divides evenly
    # and a Double otherwise, and [Math]::Min(int, double) then fails with
    # "Argument types do not match".
    $scale = [Math]::Min([double]$MaxWidth / $cropW, [double]$MaxHeight / $cropH)

    if ($scale -ge 1) {
        # Never upscale: every sprite stays at its native 1x, so sizes match the
        # games (evolutions visibly grow) and pixels stay perfectly even.
        $scale = 1
        $mode = [System.Drawing.Drawing2D.InterpolationMode]::NearestNeighbor
    }
    else {
        # Too big: smooth downscale, alpha is re-thresholded afterwards
        $mode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    }

    $newW = [Math]::Max(1, [int][Math]::Round($cropW * $scale))
    $newH = [Math]::Max(1, [int][Math]::Round($cropH * $scale))

    $stream = New-Object System.IO.MemoryStream
    $writer = New-Object System.IO.BinaryWriter $stream
    try {
        $writer.Write([uint16]$newW)
        $writer.Write([uint16]$newH)
        $writer.Write([uint16]$Frames.Count)
        $writer.Write([uint16]0)

        $dest  = New-Object System.Drawing.Rectangle 0, 0, $newW, $newH
        $attrs = New-Object System.Drawing.Imaging.ImageAttributes
        $attrs.SetWrapMode([System.Drawing.Drawing2D.WrapMode]::TileFlipXY)   # no dark fringes at the edges

        for ($i = 0; $i -lt $Frames.Count; $i++) {
            $scaled = New-Object System.Drawing.Bitmap $newW, $newH, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
            try {
                $g = [System.Drawing.Graphics]::FromImage($scaled)
                $g.InterpolationMode = $mode
                $g.PixelOffsetMode   = [System.Drawing.Drawing2D.PixelOffsetMode]::Half
                $g.CompositingMode   = [System.Drawing.Drawing2D.CompositingMode]::SourceCopy
                $g.DrawImage($Frames[$i], $dest, $minX, $minY, $cropW, $cropH, [System.Drawing.GraphicsUnit]::Pixel, $attrs)
                $g.Dispose()

                $raw = Get-BitmapBytes $scaled
                $pixels = [TDongleSpriteTools2]::ToRgb565($raw.Bytes, $newW, $newH, $raw.Stride, $AlphaThreshold, $TransparentKey)
                $writer.Write([uint16]$Delays[$i])
                $writer.Write($pixels)
            }
            finally { $scaled.Dispose() }
        }
        $attrs.Dispose()
        $writer.Flush()
        [IO.File]::WriteAllBytes($BinPath, $stream.ToArray())
    }
    finally {
        $writer.Dispose()
        $stream.Dispose()
    }
    return @{ Width = $newW; Height = $newH; Frames = $Frames.Count }
}

# Download (cached) + convert one image. Returns the size info, or $null if
# the image doesn't exist or is empty.
function Convert-ImageUrl {
    param([string]$Url, [string]$CacheName, [string]$BinPath, [int]$MaxWidth, [int]$MaxHeight)

    $cachePath = Join-Path $CacheImg $CacheName
    if (-not (Save-Url -Url $Url -Path $cachePath)) { return $null }

    $decoded = Read-ImageFrames $cachePath
    try {
        return (Write-ImageBin -Frames $decoded.Frames -Delays $decoded.Delays -BinPath $BinPath -MaxWidth $MaxWidth -MaxHeight $MaxHeight)
    }
    finally {
        foreach ($f in $decoded.Frames) { $f.Dispose() }
    }
}

# One Pokémon sprite, normal or shiny: Black/White animated if allowed and
# available, otherwise the static front sprite. Returns the size info or $null.
function Convert-PokemonSprite {
    param($Pokemon, [int]$Id, [string]$Num, [ValidateSet('default', 'shiny')][string]$Variant)

    $field   = "front_$Variant"
    $tag     = $(if ($Variant -eq 'shiny') { 'shiny-' } else { '' })
    $binPath = $(if ($Variant -eq 'shiny') { Join-Path $PackTemp "sprites\shiny\$Num.bin" } else { Join-Path $PackTemp "sprites\$Num.bin" })

    $size = $null
    if (-not $Static -and ($Id -le $LastOfficialBW -or $IncludeUnofficialAnimated)) {
        $animatedUrl = Get-JsonPath $Pokemon @('sprites', 'versions', 'generation-v', 'black-white', 'animated', $field)
        if ($animatedUrl) {
            $size = Convert-ImageUrl -Url $animatedUrl -CacheName "bw-anim-$tag$Num.gif" -BinPath $binPath `
                                     -MaxWidth $MaxSpriteSize -MaxHeight $MaxSpriteSize
        }
    }
    if (-not $size) {
        $staticUrl = Get-JsonPath $Pokemon @('sprites', $field)
        if ($staticUrl) {
            $size = Convert-ImageUrl -Url $staticUrl -CacheName "static-$tag$Num.png" -BinPath $binPath `
                                     -MaxWidth $MaxSpriteSize -MaxHeight $MaxSpriteSize
        }
    }
    return $size
}

# ---------------------------------------------------------------------------
# Build
# ---------------------------------------------------------------------------

$started = Get-Date

# Always ask for the current total (not cached), so the pack records it for update checks
$countJson = $Http.GetStringAsync("$ApiBase/pokemon-species?limit=1").GetAwaiter().GetResult() | ConvertFrom-Json
$speciesCount = [int]$countJson.count
$total = $speciesCount
if ($Limit -gt 0 -and $Limit -lt $total) { $total = $Limit }

Write-Host "PokéAPI lists $speciesCount species; building $total." -ForegroundColor Cyan

# ---- Type icons -----------------------------------------------------------
Write-Host "Type icons ($TypeIconSet)..."
$typeList = Get-ApiJson -RelativeUrl 'type?limit=100' -CacheName 'types.json'
$typeIndex = New-Object System.Collections.Generic.List[object]

foreach ($t in $typeList.results) {
    $tid = Get-IdFromUrl $t.url

    $symbolRel = $null
    $symbol = Convert-ImageUrl -Url "$SpritesBase/types/$TypeIconSet/small/$tid.png" `
                               -CacheName "type-symbol-$tid.png" `
                               -BinPath (Join-Path $PackTemp "types\symbol\$tid.bin") `
                               -MaxWidth $TypeSymbolSize -MaxHeight $TypeSymbolSize
    if ($symbol) { $symbolRel = "types/symbol/$tid.bin" }

    $badgeRel = $null
    $badge = Convert-ImageUrl -Url "$SpritesBase/types/$TypeIconSet/$tid.png" `
                              -CacheName "type-badge-$tid.png" `
                              -BinPath (Join-Path $PackTemp "types\badge\$tid.bin") `
                              -MaxWidth $TypeBadgeWidth -MaxHeight $TypeBadgeHeight
    if ($badge) { $badgeRel = "types/badge/$tid.bin" }

    if ($symbolRel -or $badgeRel) {
        $typeIndex.Add([ordered]@{ id = $tid; name = $t.name; symbol = $symbolRel; badge = $badgeRel })
    }
}
# .ToArray(), not @($typeIndex): Windows PowerShell 5.1 has a bug where @() on a
# generic List throws "Argument types do not match".
$typesJson = ConvertTo-Json -InputObject $typeIndex.ToArray() -Depth 4
[IO.File]::WriteAllText((Join-Path $PackTemp 'types\types.json'), $typesJson, $Utf8NoBom)
Write-Host ("  {0} types with icons" -f $typeIndex.Count)

# ---- Pokémon ----------------------------------------------------------------
$missingSprites = New-Object System.Collections.Generic.List[int]
$missingShiny   = New-Object System.Collections.Generic.List[int]
$animatedCount = 0
$shinyCount = 0

for ($id = 1; $id -le $total; $id++) {
    $num = '{0:D4}' -f $id
    Write-Progress -Activity 'Building Pokédex data pack' -Status "#$num" -PercentComplete (($id - 1) * 100 / $total)

    $species = Get-ApiJson -RelativeUrl "pokemon-species/$id" -CacheName "species-$num.json"
    $pokemon = Get-ApiJson -RelativeUrl "pokemon/$id"         -CacheName "pokemon-$num.json"

    $name = Get-English $species.names 'name'
    if (-not $name) { $name = $species.name }

    $sortedTypes = @($pokemon.types | Sort-Object { $_.slot })
    $typeNames = @($sortedTypes | ForEach-Object { $_.type.name })
    $typeIds   = @($sortedTypes | ForEach-Object { Get-IdFromUrl $_.type.url })

    # Sprites: animated Black/White if allowed, else the static one
    $spriteRel  = $null
    $frameCount = 0
    $size = Convert-PokemonSprite -Pokemon $pokemon -Id $id -Num $num -Variant 'default'
    if ($size) {
        $spriteRel  = "sprites/$num.bin"
        $frameCount = $size.Frames
        if ($frameCount -gt 1) { $animatedCount++ }
    }
    else {
        $missingSprites.Add($id)
    }

    $shinyRel = $null
    if (-not $NoShiny) {
        $shinySize = Convert-PokemonSprite -Pokemon $pokemon -Id $id -Num $num -Variant 'shiny'
        if ($shinySize) {
            $shinyRel = "sprites/shiny/$num.bin"
            $shinyCount++
        }
        else {
            $missingShiny.Add($id)
        }
    }

    $entry = [ordered]@{
        id        = $id
        name      = ConvertTo-Ascii $name
        genus     = ConvertTo-Ascii (Get-English $species.genera 'genus')
        types     = $typeNames
        type_ids  = $typeIds
        height_dm = [int]$pokemon.height   # decimetres
        weight_hg = [int]$pokemon.weight   # hectograms
        flavor    = Clean-FlavourText (Get-English $species.flavor_text_entries 'flavor_text')
        sprite    = $spriteRel
        frames    = $frameCount
        sprite_shiny = $shinyRel
    }
    $json = $entry | ConvertTo-Json -Compress -Depth 4
    [IO.File]::WriteAllText((Join-Path $PackTemp "data\$num.json"), $json, $Utf8NoBom)
}
Write-Progress -Activity 'Building Pokédex data pack' -Completed

# ---- Checksums + manifest ----------------------------------------------------
$lines = Get-ChildItem -Path $PackTemp -Recurse -File | Sort-Object FullName | ForEach-Object {
    $rel  = $_.FullName.Substring($PackTemp.Length + 1).Replace('\', '/')
    $hash = (Get-FileHash -Algorithm SHA256 -Path $_.FullName).Hash.ToLowerInvariant()
    "$hash  $rel"
}
$checksums = ($lines -join "`n") + "`n"
$checksumsPath = Join-Path $PackTemp 'checksums.sha256'
[IO.File]::WriteAllText($checksumsPath, $checksums, $Utf8NoBom)
$packHash = (Get-FileHash -Algorithm SHA256 -Path $checksumsPath).Hash.ToLowerInvariant()

$manifest = [ordered]@{
    format          = 'tdongle-pokedex-datapack'
    format_version  = $FormatVersion
    generated_utc   = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
    source          = $ApiBase
    species_count   = $speciesCount   # PokéAPI total at build time; firmware compares this for "update available"
    count           = $total
    animated        = $animatedCount
    shiny           = $shinyCount
    pack_hash       = $packHash
    sprites         = $(if ($Static) { 'static front_default' } else { 'generation-v black-white animated, else static front_default' })
    type_icons      = $TypeIconSet
    image_format    = [ordered]@{
        header      = 'uint16 width, uint16 height, uint16 frame_count, uint16 reserved (little-endian)'
        frame       = 'uint16 delay_ms, then width*height RGB565 pixels (little-endian, row-major)'
        transparent = '0xF81F'
        max_sprite  = $MaxSpriteSize
    }
}
[IO.File]::WriteAllText((Join-Path $PackTemp 'manifest.json'), ($manifest | ConvertTo-Json -Depth 4), $Utf8NoBom)

# Swap the new pack in only now that everything succeeded
if (Test-Path $PackFinal) { Remove-Item -Recurse -Force $PackFinal }
Move-Item $PackTemp $PackFinal

$elapsed = (Get-Date) - $started
$packSize = (Get-ChildItem -Path $PackFinal -Recurse -File | Measure-Object -Property Length -Sum).Sum
Write-Host ("Done: {0} Pokémon ({1} animated, {2} shiny) in {3:mm\:ss}, {4:N1} MB." -f $total, $animatedCount, $shinyCount, $elapsed, ($packSize / 1MB)) -ForegroundColor Green
if ($missingSprites.Count -gt 0) {
    Write-Host ("No sprite for: {0}" -f ($missingSprites -join ', ')) -ForegroundColor Yellow
}
if ($missingShiny.Count -gt 0) {
    Write-Host ("No shiny sprite for: {0}" -f ($missingShiny -join ', ')) -ForegroundColor Yellow
}
Write-Host "Copy the contents of $SdRoot to the root of the SD card."

$Http.Dispose()
