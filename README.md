# Shadow Man Remastered – Co-op Mod

An unofficial two-player online co-op mod for **Shadow Man Remastered** (Nightdive, Steam version).
A second, fully animated player joins your game over the internet, and the world stays in sync for both players.

> Unofficial fan project. Not affiliated with or endorsed by Nightdive Studios, Acclaim or the rights holders.
> You need your own copy of Shadow Man Remastered. This repository contains no game files.

## Features

- Second playable character with animations, weapons and a name tag above the head.
- Enemies, hits and deaths are synchronised between both players.
- Pickups, souls, Govis, progress and unlocked areas are shared.
- Items, Teddy warp locations and campaign flags are shared as soon as one player gets them.
- Switches, coffin gates, ropes and other scripted events are synchronised. The partner's game runs the event itself,
  without moving the partner's camera or character.
- Enemies killed by one player stay dead for the other, even if the other player arrives later or comes from another level.
- Traps and shooting statues run on the host and are mirrored to the guest.
- All weapons show on the partner, including the Violator with spinning blades, the Enseigne aura,
  the Shadowgun charge effect and charged shots, and the Calabash.
- The Teddy level-select map shows each player's name on the tile of their current area.
- **F8** teleports you to your partner (same level). Enemy health (25–500 %) can be set in the **Esc menu** ("Enemy Health (Co-op)", each press +25 %), as a slider under **Options → Game Settings**, or with **F9/F10**. The value is shared with the partner. The menu entry follows the game language (EN/DE/FR/IT/ES).
- Gad powers and secrets are shared.
- Breaking planks fall for both players.
- Cheat characters (e.g. "Play as Duppie") are shown with their real model and textures on the partner's screen.
- Connect via **Steam invite** (no port forwarding) or via **IP address**.

## Installation

Both players need the same mod version.

1. In Steam, right-click Shadow Man Remastered → *Manage* → *Browse local files*.
2. Copy the four files from `release/` into that game folder.
3. Run `coopmod_install.bat`. It renames the original `xaudio2_9redist.dll` to `xaudio2_9redist_orig.dll`
   and puts the mod in its place.
4. Enter your player name after `name=` in `coopmod.ini` (max. 15 characters).

To uninstall, run `coopmod_uninstall.bat`. If Steam verifies the game files or the game updates,
the mod may be overwritten; just run `coopmod_install.bat` again.

## Playing via Steam

No port forwarding or IP address needed. The player who sends the invite is the host.

1. Both players set `verbindung=steam` in `coopmod.ini`.
2. The host starts the game. Steam shows them to friends as "waiting for co-op partner".
3. The host invites the friend: Shift+Tab → select the friend → *Invite to play*.
   Alternatively the friend clicks *Join game* on the host in their Steam friends list.
4. The friend accepts. A running game connects immediately; otherwise Steam starts the game and it connects on launch.
5. Best connect in the main menu, then load a save.

If the invite does not work, each player can enter the other's Steam name (as shown in their friends list)
or SteamID64 after `steam_partner=`. The lower SteamID then becomes host.

Steam invite/join is implemented but has not yet been tested with two accounts.

## Playing via IP / testing on one PC

With `verbindung=ip` data goes directly over UDP port 27915.

- **Test on one PC:** keep `mode=auto` and `host_ip=127.0.0.1` and start the game twice.
  The first window becomes host, the second guest. The unfocused window barely renders,
  so switch windows to watch the other player.
- **Over the internet without Steam:** the host sets `mode=host` and forwards UDP port 27915 to their PC;
  the guest sets `mode=client` and the host's public IP after `host_ip=`. Start the host first.

## Settings (`coopmod.ini`)

| Key | Default | Meaning |
| --- | --- | --- |
| verbindung | ip | `ip` = IP address and port, `steam` = Steam invite |
| steam_partner | empty | Fallback only: partner's Steam name or SteamID64 |
| mode | auto | `auto`, `host` or `client` (only for `verbindung=ip`) |
| host_ip | 127.0.0.1 | Host's IP address for the guest |
| port | 27915 | UDP port for `verbindung=ip` |
| name | empty | Your player name, max. 15 characters |
| schrift | 1 | Name tag font, game fonts 0–13 (1 = Chalkie) |
| teleport_taste | 119 | Key for teleporting to the partner (F8), same level only |
| gegner_leben | 100 | Enemy health in percent (25–500), F9/F10 change it in game |
| leben_taste_minus / leben_taste_plus | 120 / 121 | Keys for enemy health −/+ 25 % (F9/F10) |
| schrifttest | 0 | 1 = show font samples on screen |
| anim_mode | 2 | Partner display, 2 = animated (do not change) |
| diag_log | 0 | 1 = verbose log for troubleshooting |

## Known limitations

- A partner's weapon appears only after you have held that weapon yourself once in the current level.
- Enemies respawn for the player who leaves a level and comes back, as in single player. They stay dead only for the partner.
- The game has a single aura mesh: if both players use the Enseigne at the same time, each sees only their own aura.
- The partner's Enseigne aura has no sound.
- The mod targets the current Steam build (`thoth_x64.exe`, build `6383d7b6`). A game update may break it.

## Troubleshooting

The game folder contains `coopmod_host.log` and `coopmod_gast.log`. They show whether Steam is ready,
whether a partner is connected and which role the game has. For detailed troubleshooting set `diag_log=1`,
reproduce the problem and share both logs.

## How it works

The mod is a proxy `xaudio2_9redist.dll` that forwards the XAudio2 exports to the original DLL
(`src/exports.def`) and hooks into the game at runtime. It sends player position, skeleton pose,
weapon state and game events to the partner about 20 times per second, over UDP or Steam
Networking Messages. Technical notes from reverse engineering (German) are in
`docs/reverse-engineering-notes-de.md`.

## Building

Requires MinGW-w64 (`x86_64-w64-mingw32-gcc`), e.g. on Linux, WSL or MSYS2:

```sh
./build.sh
```

This writes `release/coopmod_xaudio.dll`.
