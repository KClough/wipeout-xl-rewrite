#!/usr/bin/env bash
# wipeoutxl.elf -> wipeoutxl.cia with the HOME menu banner and icon in this folder.
# Needs smdhtool (devkitPro 3dstools) and makerom (github.com/3DSGuy/Project_CTR); MAKEROM=<path> if it is not on the PATH.
set -euo pipefail
cd "$(dirname "$0")/../.."
smdh=$(mktemp); trap 'rm -f "$smdh"' EXIT
smdhtool --create "wipEout XL" "wipEout XL" "Yash-Singh1; 3DS port" n3ds/cia/icon.png "$smdh"
"${MAKEROM:-makerom}" -f cia -o wipeoutxl.cia -elf wipeoutxl.elf -rsf n3ds/cia/wipeoutxl.rsf -icon "$smdh" -banner n3ds/cia/banner.bnr -exefslogo -target t
perl n3ds/cia/check.pl wipeoutxl.cia n3ds/cia/banner.bnr "$smdh" 000400000F7E0200
