<p align="center">
  <img src="switch/hozon.jpg" alt="Hozon icon: an ocarina" width="160">
</p>

# Hozon (保存) — Switch 2 save sync

> [!CAUTION]
> **USE AT YOUR OWN RISK. BACK UP YOUR SAVES FIRST — AND KEEP BACKING THEM UP.**
>
> Hozon reads, overwrites and restores game saves on your console and on your PC. Homebrew
> on a jailbroken Switch 2 is experimental, and a bug, a crash, a power cut, a full SD card,
> a sync tool or a wrong answer to a conflict prompt **can corrupt or erase a save for good**.
>
> **The author(s) of Hozon are not responsible for any lost, corrupted or overwritten save
> data, or for any other damage to your console, your PC or your files.** Hozon's own backups
> are a safety net, not a guarantee. Before your first sync, and regularly afterwards, make
> your own independent copy of every save you care about (for example with JKSV, and a copy
> of your PC save folder) and keep it somewhere Hozon does not touch.
>
> See [Disclaimer](#disclaimer) for the full text.

![Hozon on a Switch 2: saves listed with their status](docs/hozon-ui.png)

## Why Hozon exists

**You play the same game in two places, and you want one save that follows you.** Say you
start a game on your Switch 2 at home and carry on in an emulator on your PC, or on another
handheld. Each place keeps its own save, so progress made in one place is missing in the other.

On a PC or an Android handheld this is solved: Syncthing (or any sync tool) keeps a save
folder the same everywhere. The Switch 2 is where it breaks:

* **Its saves are not files you can reach.** They live inside the console's system storage,
  so a sync tool has nothing to point at.
* **Syncthing cannot run on it.** Syncthing is written in Go, and Go cannot build programs
  for the Switch's operating system.
* **The manual way is slow and easy to get wrong.** Export with a save manager such as JKSV,
  copy over FTP or the SD card, import on the other side — every time, in the right
  direction, without overwriting the newer save by mistake.

Hozon fills that gap. It opens the console's saves itself and syncs them with a folder on
your PC in **one button press, in both directions**: it uploads what changed on the console,
downloads what changed on the PC, and asks you when both changed. From that folder on, your
usual sync tool carries the saves to every other device.

## How it works

Hozon keeps a folder of save data in sync between a jailbroken Switch 2 and a PC. The
console mounts its saves the way JKSV does and talks HTTP to a small server on the PC; that
server exposes the folder you pick, so whatever you already use to move files between your
machines (Syncthing, rsync, a NAS, a USB stick) carries the saves from there.

```
Switch 2 (hozon.nro) ──HTTP, LAN──▶ hozon-server ──files──▶ your folder ──your tool──▶ other devices
```

* **Switch game saves**: each user save is mounted with libnx (libounce's build) and synced
  as one unit against `<TitleID>/` in the folder you serve.
* **RetroArch on the Switch**: `sdmc:/retroarch/saves` and `/states` are synced file by file
  against the `retroarch-saves` and `retroarch-states` roots.


## You need (read this first)

Hozon is a save-sync tool, **not an entry point**. It cannot install or launch kaiHEN, and it
does nothing on a console where homebrew does not already run.

* **Console:** a Switch 2 on firmware **23.0.1** with **kaiHEN already working** — you can boot
  it through its entry point and reach **hbmenu**. If hbmenu does not open yet, set that up
  first; Hozon cannot help with that step.
* **PC:** a machine on the same network, holding **the save folder you want to sync**. The
  server serves the folder you give it: if the folder is wrong or empty, nothing syncs.
* **That folder is the sync.** Console saves land in it, and whatever you already use to move
  files between machines (Syncthing, rsync, a NAS, a USB stick) carries them onward.

## The loop

1. Play on the console, **close the game**, open Hozon, press **A**.
2. Let your sync tool carry the folder to the other machine.
3. Back on the console: open Hozon, press **A**, then start the game.

## How it decides

For each game save or file it compares three states:

* **L**: what is on the console now.
* **R**: what the server has now.
* **B**: what both sides had after the last sync. This is kept in `sdmc:/switch/hozon/state.txt`.

| case | action |
|---|---|
| L = R | nothing |
| only the console changed | upload |
| only the PC changed | download |
| both changed | ask: A keep console / Y keep PC / B skip; ZL / ZR / X apply an answer to every remaining conflict |

The first sync of a game that already exists, different, on both sides counts as a conflict.

## Safety

* Before a console save is overwritten, it is copied to
  `sdmc:/switch/hozon/backups/native/<TID>/<time>/`. The last 10 copies are kept.
* The new save is read back and its hash checked. If writing fails or the save is full, the
  backup is restored.
* Before a console save is wiped, a `pending` marker naming the backup is written next to it.
  If the console loses power between the wipe and the verified write, the next run restores
  that backup before anything else touches the save.
* The server copies every file it overwrites or deletes to its history folder, outside the
  synced tree. Copies older than `HOZON_HISTORY_DAYS` (30 by default, `0` keeps them) are
  pruned.
* Two things are never done: wiping a console save because the PC copy vanished, and deleting
  the PC copy because a console save is empty.
* If a synced folder goes missing, or more than half of its tracked files vanish, nothing is
  deleted on the PC.
* Uploads are compare-and-swap (`X-Hozon-Base`). If the file changed on the PC in the
  meantime, the server answers 409 and Hozon asks you to sync again.
* The HOME button is blocked while a sync is running.
* Ignored files: `.sync-conflict-*` copies, `.stfolder`, `.stversions`, `.stignore`,
  `.yuzu_save_size`, `.nx_save_meta.bin`.

## Use the same save in an emulator

A console syncs one folder per save unit. Emulators keep the same files under their own
NAND, so pointing the emulator's title folder at the synced folder makes both sides one save.
The layout is the same in Eden and Lichii:

```sh
# <nand>/user/save/<uid>/<save id>/<TitleID>/
cp -a  <nand>/user/save/<uid>/<save id>/<TitleID>  ~/save-backup-<TitleID>
rm -rf <nand>/user/save/<uid>/<save id>/<TitleID>
ln -s  <synced folder>/<TitleID>  <nand>/user/save/<uid>/<save id>/<TitleID>
```

The save id belongs to the emulator and is not the same on two machines; only the
`<TitleID>` folder is shared. Find it with:

```sh
find <nand>/user/save -maxdepth 3 -name '<TitleID>'
```

## Syncing rules

The save is **one unit**: a sync copies a whole save, so only one side may be writing when
you sync.

1. Playing here? Sync, then play.
2. Playing there? Close that side, **sync from the other**, then play.
3. Before pressing **A** on the console, close the emulator. Before launching the emulator,
   let the console's sync finish (and give your sync tool a few seconds).
4. If Hozon asks about a conflict, the side you just used is the one to keep (`A` = console,
   `Y` = PC).

## Quick start (no Docker, no Python)

### What you need

* A **Switch 2 on 23.0.1 with kaiHEN working** — you can open hbmenu by holding R on a game.
* A **PC on the same network**, holding the save folder you want to sync (an emulator's save
  folder, for example).
* A way to write to the console's **SD card**: a card reader is the simplest, an FTP homebrew
  like Ounceshell also works.

### 1. Download from the release

* `hozon.nro` — the console side.
* `hozon-server-<os>-<arch>` — a single file, no runtime to install. (`chmod +x` it on
  Linux/macOS; on Windows just rename it to `hozon-server.exe`.)
* `hozon.ini.example` — for reference; the wizard writes the real one.

### 2. Run the wizard on the PC

```sh
chmod +x hozon-server        # Windows: hozon-server.exe --setup
./hozon-server --setup
```

It looks for the save folders, asks which to serve, generates a token, writes **`hozon.ini`**
next to itself and starts serving on `http://<your-pc-ip>:30028`. If your firewall asks,
allow that port. Leave it running.

**If it finds nothing, or the folder it picked is wrong:** the folder Hozon wants is the one
that contains one directory per game, each named with a 16-character hex title id.

```
…/nand/user/save/<user id>/<save id>/
   0100C3601518C000/     ← Civ VII
   0400486024DEC000/     ← Ocarina of Time
```

Point it there yourself:

```sh
./hozon-server --setup --root native=/path/to/that/folder
```

Where to look:

| Where you play | Typical save folder |
|---|---|
| Eden (Linux) | `~/.local/share/eden/nand/user/save/<user id>/<save id>` |
| Lichii (portable) | `<Lichii folder>/user/nand/user/save/<user id>/<save id>` |
| Eden (Windows) | `%APPDATA%\eden\nand\user\save\<user id>\<save id>` |
| RetroArch saves/states | the folders under Settings → Directory (`~/.config/retroarch/saves`, or `~/.var/app/org.libretro.RetroArch/config/retroarch/{saves,states}` for Flatpak) |

Still not sure? Start a game in your emulator and save once, then look for the folder that just
gained a subfolder named with 16 hex characters. If you have several `<save id>` folders
(one per emulator profile), pick the one whose titles you want.

### 3. Put two files on the SD card

```
sdmc:/switch/hozon/hozon.nro
sdmc:/switch/hozon/hozon.ini
```

Power the console off and use a card reader, or push them over FTP if you already have an FTP
homebrew. `hozon.ini` holds your token, so it is never in this repository.

### 4. On the console

hbmenu → `switch` → `hozon` → pick your user → press **A**. The list shows the saves on the
console; after a sync, each row says `in sync` or what happened to it.

### 5. The daily loop

Play, **close the game**, open Hozon, press **A**. Let your sync tool carry the folder to the
other machine. Before playing there, sync again — the save is one unit, so only one side should
be writing.

The server needs **write access** to every root it serves and to its history folder — it backs
up a file there before overwriting it. If you run it as a service, give it that permission;
otherwise every push from the console fails with an error.

`--setup` is only a convenience: the same binary *is* the server. To run it without the wizard:

```sh
./hozon-server --root native=/path/to/saves --root retroarch-saves=/path/to/ra/saves \
               --token "$(openssl rand -hex 16)" --port 30028
```

## Cart games: names and icons

Hozon shows each save with the game's name and icon, taken from the console's control data.
The console only has that for **installed software**: a game that exists on a cartridge and
is not installed answers nothing, even with the cart inserted (the API has no game-card
source). Those rows show `Unknown title` and a neutral icon.

You can label them once in `sdmc:/switch/hozon/names.txt`, one line per title:

```
# <title id> = <name>
0400486024DEC000 = The Legend of Zelda: Ocarina of Time
04008E001F098000 = Nintendo Switch Sports Resort
```

The title id is the long hex string under the name in the list. The file is read at start-up
and is the only way to name a save whose game is not installed; icons need the game installed.

## Moving files without a card reader (FTP)

Hozon carries a small FTP server, so you can put files on the card (or take saves off it)
while the console is running — no card reader, no second homebrew.

1. Open Hozon, press **ZL** for the settings screen.
2. The first row is **FTP server** — press **A** to start it. It listens on port **5000**.
3. From the PC, connect to `ftp://<console-ip>:5000`:
   - user: anything, e.g. `hozon`
   - password: the **token from your `hozon.ini`**
4. It serves the whole card (`sdmc:/`): `LIST`, `RETR`, `STOR`, `DELE`, `MKD`, `RMD`,
   `RNFR/RNTO`, `SIZE`, `MDTM` — passive mode, which FileZilla, Explorer and WinSCP all use.
   File managers work too: GNOME Files (*Other Locations → Connect to Server*) and Dolphin.
   They send `LIST -a` / `LIST -la`; the options are ignored, so a folder whose name starts
   with `-` has to be opened by its full path.
5. Press **A** again to stop it. It also stops when you quit Hozon.

The row shows the port and what it is doing (`listening`, `sending`, `receiving`). While a
transfer runs the screen stays responsive; the password is the same token the sync uses, so
anyone on your network who has it can write to the card — keep the server off when you don't
need it.

## Install on the Switch

1. Build the NRO (see below) or use the one attached to the release.
2. Copy `hozon.nro` and your `hozon.ini` to `sdmc:/switch/hozon/`. The ini holds the token,
   so it is not in this repository.
3. Start it from hbmenu (hold **R** on a game), pick the user, press **A**.

The console and the PC must be on the same network.

## Build and test

```bash
# ounce-devkit gives libounce, OunceVK and libkaihen
git clone --depth 1 https://github.com/ouncebrew/ounce-devkit.git /tmp/ounce-devkit
docker build -t ounce-devkit /tmp/ounce-devkit
docker run --rm -u $(id -u):$(id -g) -v "$PWD:/src" -w /src/switch ounce-devkit make   # -> switch/hozon.nro
# the hbmenu icon is switch/hozon.jpg (256x256 JPEG); delete hozon.nro to rebuild after changing it

bash tests/docker.sh     # end-to-end: real server + engine on a mock Switch, 21 checks, ASan
                         # + the FTP server on the host, driven by ftplib (8 checks)
```

The standalone server is Go, and needs only a Go toolchain to build:

```bash
cd server/go/hozon-server && ./build.sh          # -> dist/server/
```

## Not covered (yet)

* Non-Latin user nicknames: the screen font is Latin-only, so a Japanese (or other non-Latin)
  nickname shows as `Player` for now.

* Device saves, such as games that save per console rather than per user.
* Saves for games that are not on the console. Hozon cannot create a save the console has
  never made.
* Automatic background sync. That would need a sysmodule; the .nro syncs when you press A.

## Support

Hozon is free and always will be. If it saves you some time and you'd like to say thanks,
you can buy me a coffee:

<a href="https://buymeacoffee.com/theocarinaguy"><img src="https://img.shields.io/badge/Buy%20me%20a%20coffee-FFDD00?style=for-the-badge&logo=buymeacoffee&logoColor=black" alt="Buy me a coffee"></a>

Bug reports and ideas are just as welcome, in [Issues](../../issues).

## Disclaimer

Hozon is unofficial homebrew. It is not affiliated with, endorsed by or supported by Nintendo,
and it only runs on consoles that have been modified to run unsigned code. Modifying a console
may break its terms of use, void its warranty or get it banned from online services; that is
your decision and your responsibility.

Hozon is provided **"as is", without warranty of any kind**. By using it you accept that:

* **Save data can be lost.** Syncing writes to your saves on both sides. A bug, a crash, a
  power cut, a full or failing SD card, a network error, another sync tool acting at the same
  time, or choosing the wrong side in a conflict can leave a save corrupted, overwritten with
  older progress, or gone.
* **You are responsible for your own backups.** Keep independent copies of every save you care
  about, made with a different tool and stored outside every folder Hozon syncs. Make one
  before your first sync and keep making them. Hozon's built-in backups (the last 10 on the
  console, and the server's history folder) can be lost along with everything else.
* **The author(s) and contributors accept no liability** for any loss of save data, game
  progress, files, or for any damage to consoles, computers or other devices, however it is
  caused, as far as the law allows.

If you are not comfortable with that, do not use Hozon.

## License

MIT. See [LICENSE](LICENSE). The license's own "AS IS" and "no liability" terms apply on top
of the disclaimer above.
