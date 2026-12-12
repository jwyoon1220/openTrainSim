#!/bin/sh
# Downloads the photographic textures and recorded sounds the procedural railway uses into
# data/assets/ (not redistributed with the repository; docs/architecture.md "외부 에셋").
# Without them the game uses its own generated textures and synthesised sounds.
#
#   textures/<id>/   ambientCG (https://ambientcg.com), CC0 1.0, 1K JPG sets
#     Rocks006       crushed stone: the ballast bed
#     Tiles038       grey square paving: the platform top
#     Concrete034    smooth light concrete: platform walls, foundations
#   sounds/          Wikimedia Commons, "ezwa", public domain
#     Train_automatic_inner_door_opening_closing_02.ogg → psd-open.wav, psd-close.wav
#                    (the motor of an automatic sliding door: the screen doors)
#
# Needs curl, unzip and ffmpeg (sounds: ogg → 16-bit mono WAV, cut into open / close).
set -e
root="$(cd "$(dirname "$0")/.." && pwd)/data/assets"
mkdir -p "$root/textures" "$root/sounds" "$root/download"
cd "$root/download"
fetch() { [ -s "$1" ] || curl --http1.1 -fL --retry 5 -A "openTrainSim-assets/1.0" -o "$1" "$2"; }

for id in Rocks006 Tiles038 Concrete034; do
    fetch "$id.zip" "https://ambientcg.com/get?file=${id}_1K-JPG.zip"
    mkdir -p "$root/textures/$id"
    unzip -qo "$id.zip" -d "$root/textures/$id"
done

fetch psd-door.ogg "https://upload.wikimedia.org/wikipedia/commons/6/61/Train_automatic_inner_door_opening_closing_02.ogg"
if command -v ffmpeg >/dev/null 2>&1; then
    # opening: 0.40–3.0 s, closing: 8.45–13.4 s of the recording
    ffmpeg -loglevel error -y -i psd-door.ogg -ss 0.40 -to 3.0 -ac 1 -ar 44100 -af "afade=t=in:d=0.05,afade=t=out:st=2.45:d=0.15,loudnorm=I=-20" -c:a pcm_s16le "$root/sounds/psd-open.wav"
    ffmpeg -loglevel error -y -i psd-door.ogg -ss 8.45 -to 13.4 -ac 1 -ar 44100 -af "afade=t=in:d=0.05,afade=t=out:st=4.75:d=0.2,loudnorm=I=-20" -c:a pcm_s16le "$root/sounds/psd-close.wav"
else
    echo "ffmpeg not found: the screen doors keep their synthesised sounds"
fi
echo "assets in $root"
