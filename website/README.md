# VoiceStick Website

English · [简体中文](README_ZH.md)

Vue + Vite source for the VoiceStick homepage and shared desktop appcast. The site uses
`vue-i18n` for Simplified Chinese and English, and honors the language selected on the site. On a first visit, a Chinese primary browser language selects Chinese. All other or unknown preferences default to English.

Suggested GitHub Pages URL for this repository:

```text
https://78.github.io/voicestick/
```

The macOS, Windows, and Linux apps check the generated root-level appcast:

```text
https://78.github.io/voicestick/appcast.xml
```

## SF32 A3 viewer

The **SF32 A3** navigation link opens the [3D viewer](public/a3/index.html). With Vite running, open `/voicestick/a3/index.html?lang=en`. It deploys with the site using relative assets. The device completes one revolution every 14 seconds. Rotation starts automatically unless reduced motion is enabled. Click **360°** to pause or resume, or drag to rotate. Use `spin=1` or `spin=0` to control playback, or set `angle` to `left`, `right`, `front`, `rear`, `usb` or `mic` for a fixed view. Rotation and assembly views require WebGL 2 and DecompressionStream. Copper images load on demand.

`public/a3/assembly.js` lists mesh groups and the vertex count. The viewer fetches the compressed geometry from `mesh.bin` and the board textures from `front.png` and `rear.png`. Update the asset version in `a3/index.html` with each revision to avoid stale caches. The SW4 detail in Explode shows the nominal 0.10 mm gap and 0.20 mm plunger travel of C110293. The R11 board is shown with the S3.8 twin-support lid, closed side windows and transverse 23 × 19.5 × 6 mm battery. Two hooks engage at the mic end and two spring clips latch at the USB-C end. Explode shows the inner lid, both side buttons and the two internal M2×3 screws. Open `?view=1&detail=4` for the motor supports. Both side keys are single parts. Insert both from inside, then ease the right wall outward for the board edge to pass. Both pads project 1.2 mm. The 1.0 mm option is a visual comparison in either button detail. Open `?view=1&detail=7` for the left slider (0.10 mm of free travel and 1.50 mm of lever travel) or `?view=1&detail=3` for the right button. Toggle **Show housing** to inspect each mechanism. The orange release marks and blue supports are visual guides. Clip retention still needs physical testing. Solder mask openings, silkscreen and copper layers come from R11 Gerbers. The four layer images include all 205 vias, including 13 ground vias around the antenna keepout and feed. The PCB view flips the board, while all four copper images use the same top view. Presets keep the lid opaque. Finishes are illustrative. When updating the hardware revision, check the mesh, textures, layers and theme thumbnails together. In the inside view of the lid, blue marks the two cancel button stops. The gap to the flange is 0.45 mm at rest and 0.15 mm at full travel. Both S3.8 halves have a continuous 1.46 mm wall at the former left wire recess. Each of the four locating tabs has 0.04 mm of nominal lateral interference.

## Release Flow

1. Generate Sparkle keys once and keep the private key out of git:

   ```bash
   cd desktop/macos
   swift package resolve
   find .build -name generate_keys -type f -perm -111 -print -quit
   .build/artifacts/sparkle/Sparkle/bin/generate_keys --account voicestick
   ```

2. Put the public key into the app before a release build:

   ```bash
   SPARKLE_PUBLIC_ED_KEY="..." scripts/build-macos.sh --release
   ```

3. Create the DMG:

   ```bash
   scripts/make-dmg.sh
   ```

4. Upload these files to GitHub Release `v<version>`:

   ```text
   build/VoiceStick-<version>.dmg
   build/VoiceStick-<version>.zip
   ```

5. Update `website/public/appcast.xml`:

   - `url`: GitHub Release URL for the ZIP, not the DMG
   - `sparkle:edSignature`: content from `build/VoiceStick-<version>.signature`
   - `length`: byte size from `wc -c build/VoiceStick-<version>.zip`

The deployed homepage links to the latest macOS DMG, Windows MSI, and Linux
amd64 Debian package selected independently from published GitHub releases. The browser flasher reads the selected
board's manifest and downloads its `merged_url`. The deployed site uses the
Pages manifests. Local builds default to the corresponding OSS manifests.

## Develop

```bash
cd website
npm install
npm run dev
```

## Build

```bash
cd website
npm run build
```

The generated `dist/` directory is deployed to GitHub Pages. It includes `appcast.xml` and each board's manifest at `firmwares/<board>/latest/manifest.json`. The deployment copies the manifests from OSS into the `m5stack_stick_s3`, `voicestick_c3`, and `magiclick_2p5` directories. The firmware image URLs point to OSS.

## GitHub Actions

- `.github/workflows/release.yml` runs on `v*` or `firmware-v*` tags or manual dispatch. It publishes versioned firmware images and manifests to OSS and GitHub Releases. Combined releases also publish the signed macOS app. The release workflow then requests a GitHub Pages deployment.
- `.github/workflows/release-windows.yml` runs on `windows-v*` tags or manual dispatch. It signs the app and MSI through the network SafeNet signer, publishes a non-latest GitHub Release, and requests a GitHub Pages deployment.
- `.github/workflows/deploy-website.yml` runs on website changes on `main`, after a release, or when manually dispatched. It regenerates `public/appcast.xml` from the latest macOS ZIP and signature, Windows MSI, and Linux Debian package and SHA-256. It copies the OTA manifests and deploys the built website. Each platform can use a different release.

Required repository secrets for release builds:

```text
SPARKLE_PUBLIC_ED_KEY
SPARKLE_PRIVATE_ED_KEY
MACOS_CERTIFICATE_P12
MACOS_CERTIFICATE_PASSWORD
APPLE_ID
APPLE_TEAM_ID
APPLE_APP_SPECIFIC_PASSWORD
WINDOWS_SIGNER_URL
WINDOWS_SIGNER_PIN
```
