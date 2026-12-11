# More Joel outfits

This contribution adds eight selectable Joel outfits to **Bonus → Unlockables → Costumes** in the Windows port of *The Last of Us Remastered* (CUSA00552, update 1.11). The costume counter changes from **/21** to **/29**. All eight entries cost zero credits and use the same campaign-completion condition as the existing costume unlocks.

The included archive contains source code and an installer only. It does **not** include game files.

## Gallery

### Joel - Prologue

![Joel - Prologue](screenshots/joel-prologue.jpg)

### Joel - Summer

![Joel - Summer](screenshots/joel-summer.png)

### Joel - Winter

![Joel - Winter](screenshots/joel-winter.png)

### Joel - Spring

![Joel - Spring](screenshots/joel-spring.png)

### Joel - Spring Black Shirt

![Joel - Spring Black Shirt](screenshots/joel-spring-black-shirt.png)

### Joel - Spring Black Shirt & Pants

![Joel - Spring Black Shirt & Pants](screenshots/joel-spring-black-shirt-pants.png)

### Joel - Black T-Shirt

![Joel - Black T-Shirt](screenshots/joel-black-tshirt.jpg)

### Joel - Black T-Shirt & Pants

![Joel - Black T-Shirt & Pants](screenshots/joel-black-tshirt-pants.jpg)

## Outfit list

| Menu entry | Base appearance |
| --- | --- |
| Joel - Prologue | Young Joel from the opening chapter |
| Joel - Summer | The main long-sleeve summer outfit |
| Joel - Winter | Winter jacket appearance |
| Joel - Spring | Spring button-up appearance |
| Joel - Spring Black Shirt | Spring outfit with a black shirt |
| Joel - Spring Black Shirt & Pants | Spring outfit with black shirt and pants |
| Joel - Black T-Shirt | Black T-shirt variant |
| Joel - Black T-Shirt & Pants | Black T-shirt and pants variant |

I created the four black-clothing variants: Spring Black Shirt, Spring Black Shirt & Pants, Black T-Shirt, and Black T-Shirt & Pants.

## Installation

1. Download [TLOU-Remastered-Roupas-Joel-29-Pretas-Neutras.zip](TLOU-Remastered-Roupas-Joel-29-Pretas-Neutras.zip) and extract it anywhere outside the port folder.
2. Close the game and launcher.
3. Open PowerShell in the extracted folder and run the installer with the Python bundled with the port:

   ```powershell
   $port = 'C:\Games\TLOU-Remastered-windows'
   & "$port\python\python.exe" .\instalar.py --port $port
   ```

4. The installer reads the game folder saved by the launcher. To use another decrypted CUSA00552 folder, pass it explicitly:

   ```powershell
   & "$port\python\python.exe" .\instalar.py --port $port --game 'D:\Games\CUSA00552'
   ```

5. Start the game through the launcher. In **Bonus → Unlockables → Costumes**, confirm the **/29** total, buy an outfit for zero credits, select **Enable**, and accept the encounter restart prompt.

For a separately installed update, set `TLOU_UPDATE` to the same update folder used by the launcher before running the installer and before starting the game.

The installer creates `analysis/campaign-outfits/installed` inside the port and keeps the previous version in `analysis/campaign-outfits/backup-<timestamp>`.

### Disable or revert

Close the game first. Rename `analysis/campaign-outfits/installed` to `disabled` to disable the feature. To restore a previous generated overlay, move the `installed` folder from the desired backup back into `analysis/campaign-outfits`.

## How it is implemented

The installer builds an overlay from the player’s local game files; it does not distribute PS4 assets.

1. `tools/campaign_outfits.py` reads the 1.11 `patch.psarc`, `bin.psarc`, and level archives from the configured CUSA00552 installation.
2. It extends the costume store and the player-look tables with eight free entries, then patches every localized text table used by the game.
3. It adds the required campaign packages to the player resource lists, so the Summer, Winter, Spring, and Prologue appearances can be selected outside of their original chapters.
4. It creates the four black variants by cloning the appropriate outfit material records and generating adjusted BC1/RGB565 texture data. The conversion keeps visible fabric detail and removes the green cast that a naive darkening pass produces.
5. It restores high-resolution Prologue textures for the young Joel hair, skin, clothing, and intact watch from the original asset dictionaries, including mip chains.
6. It writes only generated overlays (`patch.psarc` and `build/ps4/main/bin.psarc`) under `analysis/campaign-outfits/installed`.
7. `instalar.py` adds a small, idempotent hook to `tools/probe_tlou.py`. The hook mounts the generated outfit overlay before a separately installed game update, so the added resources take priority while the rest of the port stays unchanged.

For a launcher whose `probe_tlou.py` differs from this project, the same two operations are required manually: validate the generated overlay for the active game/update pair, then append `--app0-overlay <generated-overlay>` before the update overlay in the runtime command.

## Important limitation

`Joel - Prologue` can open scripted doors, but I could not make the young Joel model open ordinary interactive doors. Selecting another outfit restores normal door interaction.
