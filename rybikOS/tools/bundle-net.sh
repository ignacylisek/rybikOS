#!/usr/bin/env bash
# Collects the network pieces of THIS Linux that get merged into the rybikOS initramfs:
#   wpa_supplicant (does the WPA2/WPA3 handshakes for Wi-Fi) with the shared libraries it needs,
#   the wireless regulatory database, and the CA certificates HTTPS needs.
#   tools/bundle-net.sh OUTDIR
# (The Wi-Fi *firmware* is not in the initramfs: 'build.sh img' puts it on the data partition.)
set -euo pipefail
OUT="${1:?usage: bundle-net.sh OUTDIR}"
rm -rf "$OUT"
mkdir -p "$OUT/usr/sbin" "$OUT/lib/x86_64-linux-gnu" "$OUT/lib64" "$OUT/lib/firmware" "$OUT/etc/ssl/certs"

# CA certificates (HTTPS in the browser and in Python)
CA=""
for c in /etc/ssl/certs/ca-certificates.crt /etc/pki/tls/certs/ca-bundle.crt /etc/ssl/cert.pem; do
  [[ -f "$c" ]] && { CA="$c"; break; }
done
if [[ -n "$CA" ]]; then
  cp -L "$CA" "$OUT/etc/ssl/certs/ca-certificates.crt"
  ln -s certs/ca-certificates.crt "$OUT/etc/ssl/cert.pem"
else
  echo "    WARNING: no CA certificate bundle found (apt install ca-certificates): HTTPS pages will fail."
fi

# wpa_supplicant
WPA="$(command -v wpa_supplicant || true)"
for c in /usr/sbin/wpa_supplicant /sbin/wpa_supplicant; do [[ -z "$WPA" && -x "$c" ]] && WPA="$c"; done
if [[ -z "$WPA" ]]; then
  echo "    WARNING: wpa_supplicant is not installed (run ./build.sh deps): Wi-Fi will not be able to connect."
else
  WPA="$(readlink -f "$WPA")"
  echo "    bundling $WPA"
  cp -L "$WPA" "$OUT/usr/sbin/wpa_supplicant"
  ldd "$WPA" | awk '/=> \//{print $3} /^[[:space:]]*\/.* \(0x/{print $1}' | sort -u | while read -r lib; do
    [[ -f "$lib" ]] || continue
    base="$(basename "$lib")"
    if [[ "$base" == ld-linux* ]]; then cp -L "$lib" "$OUT/lib64/$base"; else cp -L "$lib" "$OUT/lib/x86_64-linux-gnu/$base"; fi
  done
  strip --strip-unneeded "$OUT/usr/sbin/wpa_supplicant" 2>/dev/null || true
fi

# regulatory database: which Wi-Fi channels and power levels are allowed (small; cfg80211 reads it at boot)
for d in /lib/firmware /usr/lib/firmware; do
  for f in "$d"/regulatory.db "$d"/regulatory.db.p7s "$d"/regulatory.db.zst "$d"/regulatory.db.xz "$d"/regulatory.db.p7s.zst "$d"/regulatory.db.p7s.xz; do
    [[ -f "$f" ]] && cp -L "$f" "$OUT/lib/firmware/" || true
  done
done
echo "    -> $OUT ($(du -sh "$OUT" | cut -f1))"
