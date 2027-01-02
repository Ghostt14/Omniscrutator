# Switchblade landing page

A static page: `index.html` with inlined CSS and a few small scripts. The one built file is the launcher in the hero, and it's committed, so the page itself has no build step. All paths are relative, so it works at a domain root or under a subpath.

## Preview

```sh
bunx serve site
```

## Releases

The site deploys from `dev` to [the preview](https://dev.anoma.ly/switchblade/) and from `production` to [the public page](https://anoma.ly/switchblade/). All eight download links follow the stable channel.

After publishing a release, verify the downloads on all three platforms. Update the file sizes and version in `index.html` (including the structured data), `llms.txt` and `llms-full.txt`. Check the source link while signed out.

macOS builds are signed and notarized, and Windows builds are Authenticode-signed (verified with WinVerifyTrust by the updater). The standalone Linux updater checks SHA-256 over HTTPS. Before advertising signed Linux updates, pin `UPDATE_LINUX_ED25519_PUBKEY_HEX` in `src/updater/updater.blood` and verify the signed update path.

## Editing

- **The column** is 750 px wide, the launcher's real size, so captures are shown pixel for pixel on a 2x display.
- **Captures** are 1500×920 WebP with transparent corners, from `switchblade --demo --dark --synthetic-catalog --headless-render search.png`. Add `--headless-actions` for Actions. Never use real data. All are lossless except Weather, whose sky compresses badly.
- **`ink.js`** is the water behind the hero: the solver and shader from blood-lang.org, with this page's colors and the app icon as the light. `WINE` sets the color, `FEEL` sets how the water moves, and `[data-ink]` in the CSS swaps in a painted glow where WebGL2 is missing. It stops offscreen and draws one still frame with reduced motion.
- **The launcher** in `assets/app/` is the desktop app itself, compiled to WebAssembly and running on demo data. `tools/web/main.blood` stands in for the desktop: it supplies text widths, a clock, input and a staged Storage scan. After a change to `src/` that the page should show, run `tools/web/build.sh`, then `bun tools/web/check.mjs`, which drives the result without a browser.
  - `launcher.js` waits until the stills are near the screen, then loads the rest. With data saver on, a button loads the app on request. Reduced motion skips the staged scan and window animations. Without WebGPU, the stills and the interactive Storage drawing remain.
  - `paint.js` runs the desktop's WGSL for shapes. The browser draws text, icons and frosted backdrops.
  - `icons.js` holds the symbols and app icons, all drawn by hand. The check fails if the app asks for one it doesn't have.
  - `windows.js` holds the small windows that apps open.
  - `motion.js` gives those windows weight: throwing, tilting, bouncing off the edges, and springing in and out. It has no page code, so the check runs it with a fake clock. Its loop stops when everything is still.
  - `dax.js` is a toy after Wooly Willy: a magnet grows and combs his hair, a razor takes it off, and shaking the window shakes it loose. `head.js` sculpts his head from a distance function, and `dax-gl.js` holds the WebGL shaders. Nothing is loaded for him but code. He is only in the page's catalog (`PAGE_APPS` in `tools/web/main.blood`), not the desktop app's.
- **`storage.js`** is the fallback without WebGPU. It draws the Storage view live over `assets/storage.webp`, using the sizes, colors and springs in `src/storage`. `HOME` holds the demo's folders. Compare it with a fresh capture whenever that view changes. `assets/storage-file.webp` is the footer with a file selected.
- **The answers** are what the app returned in the demo. Run a new query before adding it.
- **The icon** is three layers cut from `assets/AppIcon-1024.png` in the repository root, so the blade can slide out of the handle. Press it to flick it.
- **`og.png`** is 1200×630, with the ink held at one moment. Rename it or add `?v=2` when it changes, because previews are cached.
- **Inter** loads only where the Apple system font is missing.
