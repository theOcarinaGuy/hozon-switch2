# Hozon (保存) — Switch 2 save sync

This is the **Switch 2 (kaiHEN)** build of Hozon. The Switch 1 / Atmosphère build lives in the
main `hozon` repo.

Syncthing can't run on a Switch (Go can't build for its OS), so Hozon gets the Switch
into the save-sync cluster another way:

```
Switch 2 (hozon.nro) ──HTTP, LAN──▶ hozon-server ──files──▶ ~/syncthing/saves/*
                                                                  │ Syncthing
                                                                  ▼
                                                     Eden on the PC / RetroArch, handhelds
```

* **Switch game saves**: each user save is mounted with libnx (libounce's build), the same way JKSV
  does it, and synced as one unit against `saves/eden/<TitleID>/`, which is the PC
  Eden's `eden` folder.
* **RetroArch on the Switch**: `sdmc:/retroarch/saves` and `/states` are synced file by
  file against `retroarch-saves` and `retroarch-states`.

## The loop

1. Play on the Switch, **close the game**, open Hozon, press **A**.
2. Play on the PC. Syncthing moves the save by itself in both directions.
3. Back on the Switch: open Hozon, press **A**, then start the game.

## How it decides

For each game save or file it compares three states:

* **L**: what is on the Switch now.
* **R**: what the server has now.
* **B**: what both sides had after the last sync. This is kept in `sdmc:/switch/hozon/state.txt`.

| case | action |
|---|---|
| L = R | nothing |
| only the Switch changed | upload |
| only the PC changed | download |
| both changed | ask: A keep Switch / Y keep PC / B skip; ZL / ZR / X apply an answer to every remaining conflict |

The first sync of a game that already exists, different, on both sides counts as a conflict.

## Safety

* Before a Switch save is overwritten, it is copied to
  `sdmc:/switch/hozon/backups/native/<TID>/<time>/`. The last 10 copies are kept.
* The new save is read back and its hash checked. If writing fails or the save is full, the backup is restored.
* Before a console save is wiped, a `pending` marker naming the backup is written next to it. If
  the console loses power between the wipe and the verified write, the next run restores that
  backup before anything else touches the save.
* The server copies every file it overwrites or deletes to `~/hozon/history/`. That folder
  is outside the Syncthing tree, and copies older than `HOZON_HISTORY_DAYS` (30 by default, 0
  keeps them) are pruned.
* Two things are never done: wiping a Switch save because the PC copy vanished, and deleting
  the PC copy because a Switch save is empty.
* If a synced folder goes missing, or more than half of its tracked files vanish, nothing is
  deleted on the PC.
* Uploads are compare-and-swap (`X-Hozon-Base`). If the file changed on the PC in the meantime,
  the server answers 409 and Hozon asks you to sync again.
* The HOME button is blocked while a sync is running.
* Ignored files: Syncthing's own files and `.sync-conflict-*` copies, `.yuzu_save_size`, and
  `.nx_save_meta.bin`.

## Use the same save in an emulator (Lichii / Eden)

The console syncs one folder per save unit. An emulator keeps the same files under its own
NAND, so pointing the emulator's title folder at the synced folder makes both sides one save:

```sh
# Eden-style nand layout: user/nand/user/save/<uid>/<save id>/<TitleID>/
# Lichii (portable): ~/Applications/Lichii/user/nand/user/save/<uid>/<save id>/<TitleID>/

# back up whatever the emulator has, then link it to the synced copy
cp -a  ~/Applications/Lichii/user/nand/user/save/0000000000000000/<save id>/<TitleID> \
       ~/Applications/Lichii-save-backup-<TitleID>
rm -rf ~/Applications/Lichii/user/nand/user/save/0000000000000000/<save id>/<TitleID>
ln -s  <synced folder>/<TitleID> \
       ~/Applications/Lichii/user/nand/user/save/0000000000000000/<save id>/<TitleID>
```

The save id belongs to the emulator and is not the same on two machines; only the
`<TitleID>` folder is shared. Find it with:

```sh
find ~/.local/share/eden/nand/user/save ~/Applications/Lichii/user/nand/user/save \
     -maxdepth 3 -name '<TitleID>'
```

## Syncing rules

The save is **one unit**: a sync copies a whole save, so only one side may be writing when
you sync.

1. Playing here? Sync, then play.
2. Playing there? Close that side, **sync from the other**, then play.
3. Before pressing **A** on the console, close the emulator. Before launching the emulator,
   let the console's sync finish (and give Syncthing a few seconds).
4. If Hozon asks about a conflict, the side you just used is the one to keep (`A` = Switch,
   `Y` = PC).

## Quick start (no Docker, no Python)

Download the `hozon-server` binary for your system from the releases. It is a single
self-contained file, about 6 MB, with no runtime to install.

```sh
chmod +x hozon-server        # macOS / Linux (not needed on Windows)
./hozon-server --setup       # Windows: hozon-server.exe --setup
```

`--setup` finds the save folders, asks which ones to serve, generates a token, writes
`hozon.ini` and starts serving. Then copy that one file to the SD card:

```
sdmc:/switch/hozon/hozon.ini
```

If it doesn't find your folders, hand them over yourself:

```sh
./hozon-server --setup --root native=/path/to/save/container
```

`--setup` is only a convenience — the same binary *is* the server. For a script or a
service, skip the wizard:

```sh
./hozon-server --root native=/saves/eden --root retroarch-saves=/saves/ra \
               --token "$(openssl rand -hex 16)" --port 30028
```

## Run the server for your own folder

The server only exposes a folder over HTTP so the console can reach it. It is not tied to any
particular machine: name the roots you want and point them at your own folders.

```sh
# Docker: one container, any folders you like
docker run -d --name hozon -p 30028:30028 \
  -e HOZON_TOKEN='change-me' \
  -e HOZON_ROOTS='native=/path/to/emulator/nand/user/save/<uid>/<save id>,retroarch-saves=/path/to/retroarch/saves,retroarch-states=/path/to/retroarch/states' \
  -v /path/to/emulator/nand/user/save/<uid>/<save id>:/saves/native \
  -v /path/to/retroarch/saves:/saves/retroarch-saves \
  -v /path/to/retroarch/states:/saves/retroarch-states \
  -v /path/to/hozon-history:/history \
  hozon-server
```

Then write `hozon.ini` to match:

```ini
server = http://<your-pc-ip>:30028
token  = change-me

[native]
remote = native

[folder retroarch-saves]
local  = sdmc:/retroarch/saves
remote = retroarch-saves
```

The names after `remote` are the root names you gave the server; nothing about the paths
reaches the console.

## Install on the Switch

Build the NRO (see below), then copy `switch/hozon.nro` and your `hozon.ini` (the token is in it,
so it is not in this repo) to `sdmc:/switch/hozon/`. Start it from hbmenu (hold R on a game).
Do not use a Switch 1 build here: hbmenu warns "built for Switch 1", and plain libnx's service
calls are not the ones the console answers under kaiHEN.

The console needs to be on the home Wi-Fi, because the server's port 30028 is bound to the LAN and
the tailnet only.

## Build and test

```bash
# ounce-devkit gives libounce, OunceVK and libkaihen
git clone --depth 1 https://github.com/ouncebrew/ounce-devkit.git /tmp/ounce-devkit
docker build -t ounce-devkit /tmp/ounce-devkit
docker run --rm -u $(id -u):$(id -g) -v "$PWD:/src" -w /src/switch ounce-devkit make   # -> switch/hozon.nro
# the hbmenu icon is switch/hozon.jpg (256x256 JPEG); delete hozon.nro to rebuild after changing it

bash tests/docker.sh     # end-to-end: real server + engine on a mock Switch, 19 checks, ASan
```

The standalone server is Go, and needs only a Go toolchain to build:

```bash
cd server/go/hozon-server && ./build.sh          # -> dist/server/
```

## Server

`~/hozon/` holds `docker-compose.yml`, `Dockerfile`, `hozon_server.py`, `.env` (the token,
mode 0600) and `history/`. The port is 30028.
Redeploy with: `scp server/* user@192.168.1.10:apps/hozon/ && ssh user@192.168.1.10 'cd ~/hozon && docker compose up -d --build'`.

## Not covered (yet)

* Device saves, such as games that save per console rather than per user.
* Saves for games that are not on the Switch. Hozon cannot create a save the console has never made.
* Automatic background sync. That would need a sysmodule; the .nro syncs when you press A.
