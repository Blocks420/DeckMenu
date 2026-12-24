#!/bin/bash
# Deck Menu installer for Steam Deck / Linux.
# In Desktop Mode: right-click this file -> "Run In Konsole".

HERE="$(cd "$(dirname "$0")" && pwd)"
echo "Deck Menu installer"
echo

# Find every Steam library, then the HITMAN 3 Retail folder in one of them.
LIBS=("$HOME/.local/share/Steam" "$HOME/.steam/steam")
for VDF in "$HOME/.local/share/Steam/steamapps/libraryfolders.vdf" "$HOME/.steam/steam/steamapps/libraryfolders.vdf"; do
    [ -f "$VDF" ] && while IFS= read -r P; do LIBS+=("$P"); done < <(grep -oP '"path"\s+"\K[^"]+' "$VDF")
done

RETAIL=""
for L in "${LIBS[@]}"; do
    if [ -d "$L/steamapps/common/HITMAN 3/Retail" ]; then RETAIL="$L/steamapps/common/HITMAN 3/Retail"; break; fi
done
[ -z "$RETAIL" ] && RETAIL=$(find /run/media -maxdepth 6 -type d -path "*/steamapps/common/HITMAN 3/Retail" 2>/dev/null | head -n1)

if [ -z "$RETAIL" ]; then
    echo "Couldn't find HITMAN World of Assassination. Is it installed through Steam?"
    read -rp "Press Enter to close."
    exit 1
fi

echo "Found the game: $RETAIL"
cp -rf "$HERE/Retail/." "$RETAIL/" || { echo "Copying failed."; read -rp "Press Enter to close."; exit 1; }

INI="$RETAIL/mods.ini"
touch "$INI"
grep -qi '^\[sdk\]' "$INI" || printf '\n[sdk]\ncrash_reporting = false\nshown_ui_toggle_warning = true\n' >> "$INI"
grep -qi '^\[deckmenu\]' "$INI" || printf '\n[DeckMenu]\n' >> "$INI"

echo
echo "Installed!"
echo
echo "One last step: in Steam, open HITMAN's Properties > Compatibility,"
echo "tick 'Force the use of a specific Steam Play compatibility tool'"
echo "and choose Proton Experimental."
echo
echo "In a level: hold LB + RB and press D-pad Down to open the menu."
read -rp "Press Enter to close."
