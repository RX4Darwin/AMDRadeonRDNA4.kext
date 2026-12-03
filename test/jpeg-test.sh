#!/bin/sh
# jpeg-test.sh: test/jpeg-test.cpp over images made here with libjpeg-turbo's cjpeg and ffmpeg (4:2:0, 4:2:2, 4:4:4, grey,
# restart intervals, odd sizes, EXIF-style APP segments, motion JPEG without tables; progressive, arithmetic-coded and
# ffmpeg-4:2:2 ones that must be declined), each stream the card would be given decoded by djpeg and compared with the original's decode. Needs cjpeg, djpeg, ffmpeg.
set -e
cd "$(dirname "$0")/.."
t=$(mktemp -d)
c++ -std=c++17 -O1 -Itools/metal/native test/jpeg-test.cpp tools/metal/native/RDNA4JPEG.cpp -o "$t/jpeg-test"
ffmpeg -loglevel error -f lavfi -i testsrc2=size=1280x720 -frames:v 1 "$t/src.ppm"
ffmpeg -loglevel error -f lavfi -i testsrc2=size=333x197 -frames:v 1 "$t/odd.ppm"
cjpeg -quality 90 -sample 2x2 "$t/src.ppm" > "$t/s420.jpg"
cjpeg -quality 90 -sample 2x1 "$t/src.ppm" > "$t/s422.jpg"
cjpeg -quality 95 -sample 1x1 "$t/src.ppm" > "$t/s444.jpg"
cjpeg -quality 80 -grayscale "$t/src.ppm" > "$t/grey.jpg"
cjpeg -quality 85 -restart 3 "$t/src.ppm" > "$t/restart.jpg"
cjpeg -quality 85 -optimize "$t/odd.ppm" > "$t/odd.jpg"
cjpeg -progressive "$t/src.ppm" > "$t/no-progressive.jpg"
cjpeg -arithmetic "$t/src.ppm" > "$t/no-arithmetic.jpg"
ffmpeg -loglevel error -i "$t/src.ppm" -pix_fmt yuvj420p -q:v 3 "$t/ffmpeg.jpg"
# Motion JPEG without its Huffman tables, as AVI files carry it: the DHT segments cut out of ffmpeg's frame.
ffmpeg -loglevel error -i "$t/src.ppm" -pix_fmt yuvj420p -q:v 4 -huffman default "$t/mjpeg-src.jpg"
# ffmpeg's 4:2:2 (chroma 1x2 beside luma 2x2, 16x16 blocks): declined (it stopped the decoder on the card).
ffmpeg -loglevel error -i "$t/src.ppm" -pix_fmt yuvj422p -q:v 4 "$t/no-ffmpeg422.jpg"
python3 - "$t/mjpeg-src.jpg" "$t/mjpeg-nodht.jpg" <<'PY'
import sys
d=open(sys.argv[1],'rb').read(); o=bytearray(d[:2]); i=2
while True:
    m=d[i+1]; l=d[i+2]<<8|d[i+3]
    if m!=0xc4: o+=d[i:i+2+l]
    i+=2+l
    if m==0xda: break
o+=d[i:]; open(sys.argv[2],'wb').write(o)
PY
# An APP1 segment (as EXIF) and a comment before the tables.
python3 - "$t/s420.jpg" "$t/app.jpg" <<'PY'
import sys
d=open(sys.argv[1],'rb').read(); app=b'Exif\0\0'+bytes(200); com=b'a comment'
open(sys.argv[2],'wb').write(d[:2]+b'\xff\xe1'+(len(app)+2).to_bytes(2,'big')+app+b'\xff\xfe'+(len(com)+2).to_bytes(2,'big')+com+d[2:])
PY
mkdir "$t/out"
"$t/jpeg-test" -o "$t/out" "$t"/*.jpg
fail=0
for f in "$t"/out/*.jpg; do
	n=$(basename "$f")
	if [ "$n" = mjpeg-nodht.jpg ]; then ref="$t/mjpeg-src.jpg"; else ref="$t/$n"; fi
	if [ "$(djpeg -dct int "$ref" | md5)" = "$(djpeg -dct int "$f" | md5)" ]; then echo "$n: decodes as the original"
	else echo "$n: FAIL, decodes differently"; fail=1; fi
done
command rm -rf "$t"
exit $fail
