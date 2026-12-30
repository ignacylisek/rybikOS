#!/usr/bin/env bash
# Builds a SMALL ffmpeg for the rybikOS browser (video, sound, and picture formats the browser cannot decode itself).
#   tools/build-ffmpeg.sh OUTDIR
# Downloads the FFmpeg source (GitHub), compiles only what a web browser needs (H.264, HEVC, VP8/VP9, AV1, AAC, MP3, Opus,
# Vorbis, FLAC... MP4, WebM/Matroska, HLS, HTTP/HTTPS) and copies the program with the shared libraries it needs into OUTDIR
# (to be merged into the initramfs). Needs: gcc make nasm pkg-config libdav1d-dev libmbedtls-dev zlib1g-dev (./build.sh deps).
set -euo pipefail
OUT="${1:?usage: build-ffmpeg.sh OUTDIR}"
VER="${FFMPEG_VERSION:-7.1.1}"
WORK="${FFMPEG_WORK:-$(dirname "$OUT")/ffmpeg-src}"
mkdir -p "$WORK"

if [[ ! -d "$WORK/FFmpeg-n$VER" ]]; then
  echo "    downloading FFmpeg $VER"
  curl -fL --retry 3 -o "$WORK/ffmpeg.tar.gz" "https://github.com/FFmpeg/FFmpeg/archive/refs/tags/n$VER.tar.gz"
  tar -C "$WORK" -xzf "$WORK/ffmpeg.tar.gz"
  rm -f "$WORK/ffmpeg.tar.gz"
fi
cd "$WORK/FFmpeg-n$VER"

if [[ ! -f .rybikos-configured ]]; then
  echo "    configuring FFmpeg (small build)"
  DEC="h264,hevc,vp8,vp9,libdav1d,mpeg4,mpeg2video,mpeg1video,theora,mjpeg,png,gif,bmp,webp,aac,aac_latm,mp3,mp3float,opus,vorbis,flac,alac,ac3,eac3,pcm_s16le,pcm_s16be,pcm_u8,pcm_f32le,pcm_alaw,pcm_mulaw,rawvideo"
  DEM="mov,matroska,ogg,mp3,aac,flac,wav,hls,mpegts,mpegps,avi,flv,gif,image_jpeg_pipe,image_png_pipe,image_webp_pipe,image_bmp_pipe,image2,concat,ac3,eac3,m4v,h264,hevc"
  ./configure --prefix="$PWD/inst" --disable-everything --disable-autodetect --disable-doc --disable-debug \
    --disable-ffplay --disable-ffprobe --disable-avdevice --disable-postproc \
    --enable-ffmpeg --enable-network --enable-pthreads --enable-zlib --enable-libdav1d --enable-mbedtls --enable-version3 \
    --enable-decoder="$DEC" --enable-demuxer="$DEM" --enable-parsers --enable-bsfs \
    --enable-protocol=file,pipe,http,https,tcp,tls,crypto,hls,data \
    --enable-muxer=rawvideo,pcm_s16le,null,image2pipe,mjpeg,image2 --enable-encoder=rawvideo,pcm_s16le,mjpeg,png \
    --enable-filter=scale,format,aformat,aresample,null,anull,fps,pad,crop,setsar,transpose \
    --extra-cflags="-O2" --extra-libs="-lmbedtls -lmbedx509 -lmbedcrypto" > configure.log 2>&1 || { tail -30 configure.log; echo "FFmpeg configure failed (see $PWD/configure.log)"; exit 1; }
  touch .rybikos-configured
fi

echo "    compiling FFmpeg (a few minutes)"
make -j"$(nproc)" ffmpeg > make.log 2>&1 || { tail -30 make.log; echo "FFmpeg build failed (see $PWD/make.log)"; exit 1; }

rm -rf "$OUT"
mkdir -p "$OUT/bin" "$OUT/lib/x86_64-linux-gnu" "$OUT/lib64"
cp ffmpeg "$OUT/bin/ffmpeg"
strip --strip-unneeded "$OUT/bin/ffmpeg"
ldd ffmpeg | awk '/=> \//{print $3} /^[[:space:]]*\/.* \(0x/{print $1}' | sort -u | while read -r lib; do
  [[ -f "$lib" ]] || continue
  base="$(basename "$lib")"
  if [[ "$base" == ld-linux* ]]; then cp -L "$lib" "$OUT/lib64/$base"; else cp -L "$lib" "$OUT/lib/x86_64-linux-gnu/$base"; fi
done
# name lookup (DNS) for the dynamic programs: glibc loads these two by name at run time
for n in libnss_dns.so.2 libnss_files.so.2 libresolv.so.2; do
  for d in /lib/x86_64-linux-gnu /usr/lib/x86_64-linux-gnu; do
    [[ -f "$d/$n" ]] && { cp -L "$d/$n" "$OUT/lib/x86_64-linux-gnu/$n"; break; }
  done
done
strip --strip-unneeded "$OUT"/lib/x86_64-linux-gnu/*.so* 2>/dev/null || true
echo "    -> $OUT ($(du -sh "$OUT" | cut -f1))"
