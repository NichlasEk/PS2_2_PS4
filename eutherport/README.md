# EutherPort · Gradius V PS4 Installer

Publik, helt ren PS4-installer (`IV0000-EPRT20712_00-GRADIUSINSTALL01.pkg`, titel-ID `EPRT20712`) byggd på `OrbisRecompProvisioner` enligt samma modell som *Sonic Unleashed EutherPort*.

Installern innehåller **0 byte upphovsrättsskyddad spelkod eller speldata** (varken `SLUS_207.12`, rekompilerad EE/VU1-kod eller `GRADIUS_V.iso`). All översättning, kompilering (`binji/wasm-clang`), länkning (`lld`) och FSELF-konvertering (`create-fself.wasm`) sker lokalt i spelarens webbläsare (Firefox/Chrome) från spelarens egen lagliga **Gradius V (NTSC-U `SLUS-20712`)** ISO eller BIN.

## Användning på PS4
1. Installera och starta **EutherPort Gradius V Installer** (`EPRT20712`) på PS4.
2. Öppna adressen på TV:n (`http://eutherport.local` eller `http://<PS4_IP>:8080`, eller skanna QR-koden) i Firefox/Chrome på en dator på samma nätverk.
3. Släpp din lagliga `GRADIUS_V.iso` (2048 B/sektor) eller råa `.bin` (2352 B/sektor) för `SLUS-20712`.
4. Webbläsaren verifierar `SLUS_207.12`, översätter EE + alla 8 VU1-mikroprogram (via `vu1-ranges.tsv`), kompilerar alla 59 enheter parallellt (cachelagras i IndexedDB vid avbrott), länkar `eboot.bin` och skickar `GRADIUS_V.iso` + `kernel-image.bin` + `eboot.bin` till PS4:an.
5. PS4:an bygger det verifierade slutpaketet `/data/pkg/EutherPort-GradiusV-SLUS20712.pkg` (AES-XTS + SHA-256). Installera det via GoldHEN Package Installer!

## Bygga om installern lokalt
```bash
# 1. Förbered ren runtime + referens-EBOOT i WASM-verktygskedjan
python3 eutherport/browser/reference/prepare_inputs.py
python3 eutherport/browser/reference/compile_all.py
(cd build/browser-compiler && node ../../eutherport/browser/reference/link_game.cjs)

# 2. Skapa game.recipe (strippar eboot.bin + kernel-image.bin) och bygg installer-PKG
python3 eutherport/package_recipe.py <ref.pkg> build/browser-compiler/fixture/eboot.bin build/kernel-image.bin build/browser-compiler/fixture/game.recipe
python3 eutherport/build_installer.py /sökväg/till/OrbisRecompProvisioner
```
Resultat: `build/eutherport-installer/IV0000-EPRT20712_00-GRADIUSINSTALL01.pkg`.
