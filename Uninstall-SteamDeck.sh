#!/bin/bash
# Removes Deck Menu. Right-click this file -> "Run In Konsole".
LIBS=("$HOME/.local/share/Steam" "$HOME/.steam/steam")
for VDF in "$HOME/.local/share/Steam/steamapps/libraryfolders.vdf" "$HOME/.steam/steam/steamapps/libraryfolders.vdf"; do
    [ -f "$VDF" ] && while IFS= read -r P; do LIBS+=("$P"); done < <(grep -oP '"path"\s+"\K[^"]+' "$VDF")
done
RETAIL=""
for L in "${LIBS[@]}"; do
    [ -d "$L/steamapps/common/HITMAN 3/Retail" ] && { RETAIL="$L/steamapps/common/HITMAN 3/Retail"; break; }
done
[ -z "$RETAIL" ] && RETAIL=$(find /run/media -maxdepth 6 -type d -path "*/steamapps/common/HITMAN 3/Retail" 2>/dev/null | head -n1)
if [ -z "$RETAIL" ]; then echo "Couldn't find the game."; read -rp "Press Enter to close."; exit 1; fi
rm -f "$RETAIL/dinput8.dll" "$RETAIL/mods/DeckMenu.dll"
echo "Deck Menu removed (the game now starts without mods)."
read -rp "Press Enter to close."
