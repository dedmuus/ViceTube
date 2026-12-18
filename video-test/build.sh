#!/bin/sh
# Builds the video test plugin (mingw-w64) and a 20 s test clip with a beep each second (ffmpeg).
# VISE: path to a VISE source checkout (for sdk/include and core/include).
set -e
cd "$(dirname "$0")"
# the queue page goes inside the plugin as a C++ string
python3 plugin/make_page.py
x86_64-w64-mingw32-g++ -std=c++17 -O2 -shared -o vicetube-video.asi plugin/vicetube_video.cpp plugin/pad_input.cpp plugin/remote_server.cpp plugin/qrcodegen.cpp \
  -I"$VISE/sdk/include" -I"$VISE/core/include" -static -static-libgcc -static-libstdc++ \
  -lmfplat -lmfreadwrite -lmfuuid -lole32 -luuid -lpropsys -lurlmon -lhid -lsetupapi -lws2_32 -lshell32
FONT=$(fc-list | grep -i "DejaVuSans-Bold.ttf" | head -1 | cut -d: -f1)
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "testsrc2=size=320x180:rate=30:duration=20" \
  -f lavfi -i "sine=frequency=660:beep_factor=4:duration=20:sample_rate=44100" \
  -vf "drawtext=fontfile=$FONT:text='ViceTube test %{eif\:t\:d}s':x=(w-tw)/2:y=h-30:fontsize=18:fontcolor=white:box=1:boxcolor=black@0.6" \
  -c:v libx264 -profile:v main -pix_fmt yuv420p -c:a aac -b:a 96k -ac 2 -movflags +faststart clip.mp4
