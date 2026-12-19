# Dinero Symbol Pack

The Dinero mark is a transparent orange D (`#FF993D`) with two vertical strokes. Preserve the gap after the D’s upright and the gap between the strokes. At 16 px both gaps in the small variant occupy a full pixel.

The [master artwork](../dinero-coin.svg) and `dinero-symbol-small.svg` are the inputs to `scripts/render-dinero-icon.sh`. Use the desktop 1024 px PNG as the iOS app icon layer and Android reference. Keep the paths aligned with the native Qt painter and the mobile clients.

## Files
- `dinero-symbol.svg`: primary Dinero currency symbol
- `dinero-symbol-small.svg`: small-size version for 16-24px UI
- `dinero-symbol.css`: immediate web usage (SVG mask) + icon-font wiring
- `dinero-symbol-map.json`: codepoint mapping for icon-font generation

## Quick Web Use (no font needed)
```html
<link rel="stylesheet" href="dinero-symbol.css">
<span class="din-symbol-icon" aria-label="Dinero"></span>
```

## Typed Icon-Font Mode
Use the mapping from `dinero-symbol-map.json`:
- `U+E900` -> primary symbol
- `U+E901` -> small symbol

After generating `DineroSymbol.woff2` (or `.ttf`) and placing it next to the CSS:
```html
<span class="din-symbol-font" aria-label="Dinero"></span>
```

## iOS/App fallback guidance
- Keep `DIN` as fallback ticker text.
- Use SVG-rendered symbol in design surfaces and iconography.
- If you add a custom app font later, map `U+E900/U+E901` to these glyphs.
