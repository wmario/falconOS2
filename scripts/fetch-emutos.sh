#!/bin/sh
# Download the EmuTOS 512 KiB ROM (GPL) used by run-hatari.sh into rom/.
# The archive checksum is verified before extraction.
set -e
cd "$(dirname "$0")/.."

VERSION=1.3
ZIP="emutos-512k-$VERSION.zip"
URL="https://sourceforge.net/projects/emutos/files/emutos/$VERSION/$ZIP/download"
SHA256=65fcee085560745aaa8d9938bd35f7b2fe6277b035cc8146c349dcad4a5bc4c5
IMG=etos512us.img

mkdir -p rom
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

curl -fsSL -o "$tmp/$ZIP" "$URL"
echo "$SHA256  $tmp/$ZIP" | sha256sum -c -
python3 -I -c "import sys, zipfile; z = zipfile.ZipFile(sys.argv[1]); \
open(sys.argv[3], 'wb').write(z.read(sys.argv[2]))" \
    "$tmp/$ZIP" "emutos-512k-$VERSION/$IMG" "rom/$IMG"
echo "rom/$IMG ready"
