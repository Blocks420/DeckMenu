# Deck Menu

A controller-only cheat menu for **HITMAN World of Assassination** on the Steam Deck (SteamOS). Black and red, BO2-style menus.

Made by Blocks. Built on [ZHMModSDK](https://github.com/OrfeasZ/ZHMModSDK) 4.2.1 by OrfeasZ.

**Steam Deck only.** It hasn't been tested on Windows.

## Install (Steam Deck, Desktop Mode)

1. Download `DeckMenu` from the release page and extract it. The full package with the installer is in the release assets.
2. Right-click `Install-SteamDeck.sh` and choose **Run In Konsole**.
3. In Steam, open HITMAN's **Properties > Compatibility**, tick **Force the use of a specific Steam Play compatibility tool**, and choose **Proton Experimental**.

To remove it, right-click `Uninstall-SteamDeck.sh` and choose **Run In Konsole**.

## Controls

- **Open / close:** hold LB + RB, press D-pad Down
- **Move:** D-pad Up / Down
- **Select:** A (or D-pad Right to enter a submenu)
- **Change:** D-pad Left / Right
- **Back / close:** B

Menus: Self, Movement, Weapons, NPCs, Items, World, Freelancer.

## Cheats

- **Self:** god mode, refill health, invisible, fix stuck 47
- **Movement:** 47's speed (1x-5x), fly/noclip, free camera, quick save, quick load, save position, load position
- **Weapons:** infinite ammo, no reload, no recoil, perfect accuracy, rapid fire, one-hit kills, bullets go through walls
- **NPCs:** pick an NPC (mission NPCs first); bring, go to, kill or revive them; kill or revive everyone; spawn NPC, hide all bodies, bring all NPCs
- **Items:** category picker, give item, spawn it in front of you, get key hacker + lockpick
- **World:** game speed, forge mode (move objects and NPCs), wear outfit, take nearest outfit, bring all items
- **Freelancer:** reveal the leader in showdowns, campaign layout (normal / random / repeat last)

Shortcuts with the menu closed: LB + RB + D-pad Left = quick save, LB + RB + D-pad Right = quick load.

Your cheats are remembered between sessions in `mods.ini` under `[DeckMenu]`.

## Credits and license

- Deck Menu: Blocks
- ZHMModSDK: OrfeasZ and contributors

Deck Menu is free software under the GNU General Public License v3.0, the same license as ZHMModSDK. See [LICENSE](LICENSE).

## Building

Deck Menu is a ZHMModSDK plugin. Build it with the ZHMModSDK toolchain, then copy `DeckMenu.dll` into `Retail/mods/`. The build setup for this repo is not included yet.
