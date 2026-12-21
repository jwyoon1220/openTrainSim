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
#   sounds/ambience/<category>/   radio aporee field recordings (archive.org), Public Domain Mark 1.0:
#                    tools/AmbienceSources.txt lists them (wind in trees / grass, strong wind, light and
#                    heavy rain, dawn chorus, birds by day, crickets, cicadas, streams, a distant town);
#                    each cut to 90 s, 32 kHz mono, loudness-normalised (the game's ambience beds)
#
#   sounds/ (optional, yt-dlp)   YouTube recordings of the real announcements (copyrighted: they
#                    stay in data/, never in the repository)
#     VTFsOpIKvrQ    "지하철 출입문 안내방송, 경고음 [코레일/서울교통공사]": 22.8–33.6 s, 서울교통공사
#                    chime, "출입문 닫습니다" twice, warning tone → psd-chime.wav (doors closing)
#     u7LUedlbl8s    "(상행선) 당역통과 안내방송" → pass-up.wav
#     wqwiAO_gWNg    "(하행선) 당역통과 안내방송" → pass-down.wav
#
# Needs curl, unzip and ffmpeg (sounds: ogg → 16-bit mono WAV, cut into open / close); yt-dlp for
# the announcements (without it the closing chime is synthesised and passing trains are silent).
set -e
tools="$(cd "$(dirname "$0")" && pwd)"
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
if command -v ffmpeg >/dev/null 2>&1; then
    # the ambience: every recording in tools/AmbienceSources.txt, 90 s from 5 s in, faded at both ends
    grep -v '^#' "$tools/AmbienceSources.txt" | while read -r category id title; do
        [ -n "$id" ] || continue
        out="$root/sounds/ambience/$category/$id.wav"
        [ -s "$out" ] && continue
        mkdir -p "$root/sounds/ambience/$category" ambience
        if [ ! -s "ambience/$id.mp3" ]; then
            name=$(curl -fsL --max-time 60 -A "openTrainSim-assets/1.0" "https://archive.org/metadata/$id/files" | grep -o '"name":"[^"]*\.mp3"' | head -n 1 | sed 's/"name":"//; s/"$//')
            [ -n "$name" ] || { echo "ambience: $id has no mp3, skipped"; continue; }
            # (its first 4 MB: more than the 95 s used; some of archive.org's servers are slow)
            curl --http1.1 -fsL --retry 3 --max-time 300 -r 0-4194303 -A "openTrainSim-assets/1.0" -o "ambience/$id.mp3" "https://archive.org/download/$id/$name" \
                || { echo "ambience: $id not downloaded"; rm -f "ambience/$id.mp3"; continue; }
        fi
        ffmpeg -nostdin -loglevel error -y -ss 5 -t 90 -i "ambience/$id.mp3" -ac 1 -ar 32000 \
            -af "highpass=f=30,afade=t=in:d=1.5,areverse,afade=t=in:d=1.5,areverse,loudnorm=I=-24:TP=-3" -c:a pcm_s16le "$out" \
            || echo "ambience: $id not converted"
    done
fi
if command -v yt-dlp >/dev/null 2>&1 && command -v ffmpeg >/dev/null 2>&1; then
    yt() { [ -s "$1.wav" ] || yt-dlp -q --no-playlist -x --audio-format wav -o "$1.%(ext)s" "https://youtu.be/$1"; }
    yt VTFsOpIKvrQ && ffmpeg -loglevel error -y -i VTFsOpIKvrQ.wav -ss 22.8 -to 33.6 -ac 1 -ar 44100 -af "afade=t=in:d=0.03,afade=t=out:st=10.5:d=0.3,loudnorm=I=-18" -c:a pcm_s16le "$root/sounds/psd-chime.wav"
    yt u7LUedlbl8s && ffmpeg -loglevel error -y -i u7LUedlbl8s.wav -ss 0.6 -to 23.1 -ac 1 -ar 44100 -af "afade=t=out:st=22.2:d=0.3,loudnorm=I=-18" -c:a pcm_s16le "$root/sounds/pass-up.wav"
    yt wqwiAO_gWNg && ffmpeg -loglevel error -y -i wqwiAO_gWNg.wav -ss 0.0 -to 23.1 -ac 1 -ar 44100 -af "afade=t=out:st=22.8:d=0.3,loudnorm=I=-18" -c:a pcm_s16le "$root/sounds/pass-down.wav"
else
    echo "yt-dlp not found: the closing chime stays synthesised, no passing announcements"
fi
echo "assets in $root"
