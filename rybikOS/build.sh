#!/usr/bin/env bash
# rybikOS build script: Linux kernel + from-scratch init, menu and shell.
#
#   ./build.sh deps       install build dependencies (Debian/Ubuntu, needs sudo)
#   ./build.sh python     bundle this Linux's Python into build/pyroot (done automatically by 'userland')
#   ./build.sh net        bundle wpa_supplicant + CA certificates into build/netroot (done automatically by 'userland')
#   ./build.sh userland   compile init + menu + shell + desktop, add Python, pack the initramfs
#   ./build.sh kernel     get the Linux kernel: Ubuntu's signed one (default, works with Secure Boot) or build your own (KERNEL_FLAVOR=own)
#   ./build.sh iso        make a bootable rybikOS.iso (BIOS + UEFI, no file saving)
#   ./build.sh img        make rybikOS.img: bootable disk image WITH a data partition, needs sudo
#   ./build.sh usb DEV    write rybikOS.img to a USB drive, e.g. sudo ./build.sh usb /dev/sdb
#   ./build.sh run        boot in QEMU in this terminal, with a saved test disk (quit: Ctrl-A then X)
#   ./build.sh run-iso    boot the ISO in a QEMU window (with a saved test disk)
#   ./build.sh run-img    boot the disk image in a QEMU window
#   ./build.sh run-gui    boot kernel + initramfs in a QEMU window (quickest way to try the desktop)
#   ./build.sh all        userland + kernel + iso  (default)
#
# Optional environment variables:
#   KERNEL_FLAVOR=ubuntu  (default) Ubuntu's signed kernel + signed boot loader: boots with Secure Boot ON, nothing to change in the BIOS.
#                         Needs an Ubuntu machine (WSL Ubuntu is fine) to download them. Run './build.sh deps' first.
#   KERNEL_FLAVOR=own     build the kernel from kernel.org yourself: Secure Boot has to be OFF. (Takes a long time.)
#   KERNEL_SERIES=6.12    for KERNEL_FLAVOR=own: kernel series to download (newest patch release is picked)
#   FORCE=1               let 'usb' write to a drive that is not flagged as removable
#   NOMEDIA=1             build without ffmpeg (about 16 MB smaller; the browser then shows pictures but cannot play video or sound)
#   NOPYTHON=1            build without Python (smaller image, the Code app then cannot run programs)
#   NOWIFI_FW=1           'img': do not copy Wi-Fi firmware to the data partition (smaller image, no Wi-Fi)
#   PYTHON=/usr/bin/python3.12   which Python to bundle (default: python3 from your PATH)
set -euo pipefail

cd "$(dirname "$0")"
ROOT="$PWD"
BUILD="$ROOT/build"
OUT="$ROOT/out"
KERNEL_SERIES="${KERNEL_SERIES:-6.12}"
DATA_LABEL="rybikos-data"
FLAVOR="${KERNEL_FLAVOR:-ubuntu}"
UB="$BUILD/ubuntu"
ESP_MB=160
IMG_MB=896

mkdir -p "$BUILD" "$OUT"

need() { command -v "$1" >/dev/null 2>&1 || { echo "Missing tool: $1 (try: ./build.sh deps)"; exit 1; }; }

deps() {
  sudo apt-get update
  sudo apt-get install -y build-essential flex bison bc libssl-dev libelf-dev \
    cpio gzip xz-utils curl grub-pc-bin grub-efi-amd64-bin grub-common xorriso mtools qemu-system-x86 \
    parted gdisk dosfstools e2fsprogs util-linux python3 ca-certificates libmbedtls-dev \
    wpasupplicant wireless-regdb kmod \
    nasm pkg-config zlib1g-dev libdav1d-dev
  # Wi-Fi firmware (needed by most adapters). Ubuntu 24.04+ splits it into packages, older systems have one big one.
  sudo apt-get install -y linux-firmware-intel-wireless linux-firmware-qualcomm-wireless \
      linux-firmware-realtek linux-firmware-mediatek linux-firmware-broadcom-wireless \
    || sudo apt-get install -y linux-firmware \
    || sudo apt-get install -y firmware-iwlwifi firmware-atheros firmware-realtek firmware-brcm80211 firmware-misc-nonfree \
    || echo "WARNING: could not install Wi-Fi firmware; Wi-Fi will only work for adapters that need none."
  # wpa_supplicant is started by rybikOS itself, not by this Linux
  sudo systemctl disable --now wpa_supplicant 2>/dev/null || true
}

python_bundle() {
  echo "==> Bundling Python"
  bash tools/bundle-python.sh "$BUILD/pyroot"
}

net_bundle() {
  echo "==> Bundling wpa_supplicant and CA certificates"
  bash tools/bundle-net.sh "$BUILD/netroot"
}

# Copies the Wi-Fi firmware of THIS Linux into $1 (the data partition's /firmware folder).
copy_firmware() {
  local dest="$1" src="" d
  for d in /lib/firmware /usr/lib/firmware; do [[ -d "$d" ]] && { src="$d"; break; }; done
  [[ -n "$src" ]] || { echo "    no /lib/firmware here: skipping Wi-Fi firmware (run ./build.sh deps)"; return 0; }
  mkdir -p "$dest"
  local list=() p
  shopt -s nullglob
  for p in intel/iwlwifi iwlwifi-* ath9k_htc ath10k ath11k ath12k ar5523* htc_* carl9170* brcm cypress mediatek mt7* \
           rtlwifi rtw88 rtw89 rtl_nic rtl8* rt2*.bin* rt3*.bin* rt73* rt28* mrvl libertas wil6210* regulatory.db regulatory.db.p7s ; do
    [[ -e "$src/$p" || -L "$src/$p" ]] && list+=("$p")
  done
  shopt -u nullglob
  ((${#list[@]})) || { echo "    no Wi-Fi firmware found in $src (run ./build.sh deps)"; return 0; }
  tar -C "$src" -cf - "${list[@]}" | tar -C "$dest" -xf -
  echo "    Wi-Fi firmware: $(du -sh "$dest" | cut -f1) copied from $src"
}


# The kernel file used by iso/img/run for the chosen flavor.
kernel_file() {
  if [[ "$FLAVOR" == "ubuntu" ]]; then echo "$OUT/vmlinuz-ubuntu"; else echo "$OUT/vmlinuz"; fi
}

check_flavor() {
  if [[ "$FLAVOR" == "ubuntu" ]]; then
    local id=""
    [[ -r /etc/os-release ]] && id="$(. /etc/os-release; echo "${ID:-}")"
    if [[ "$id" != "ubuntu" ]]; then
      echo "NOTE: this is not Ubuntu ($id), so Ubuntu's signed kernel cannot be downloaded here."
      echo "      Using KERNEL_FLAVOR=own (your own kernel; Secure Boot must be off). Use an Ubuntu/WSL Ubuntu to get Secure Boot support."
      FLAVOR=own
    fi
  fi
}

# Downloads Ubuntu's signed boot chain and kernel (shim -> GRUB -> kernel, all signed so Secure Boot accepts them)
# and cuts the kernel's driver modules down to what rybikOS needs.
ubuntu_fetch() {
  need apt-get; need apt-cache; need dpkg-deb; need depmod
  local ver
  ver="$(apt-cache depends linux-image-generic 2>/dev/null | sed -n 's/^ *Depends: linux-image-\([0-9][^ ]*-generic\)$/\1/p' | head -1)"
  [[ -n "$ver" ]] || { echo "Could not find Ubuntu's kernel package (linux-image-generic). Run './build.sh deps' first."; exit 1; }
  local th; th="$(sha1sum tools/trim-modules.py | cut -c1-12)"
  if [[ -f "$UB/version" && "$(cat "$UB/version")" == "$ver" && -f "$UB/trimhash" && "$(cat "$UB/trimhash")" == "$th" && -f "$OUT/vmlinuz-ubuntu" && -d "$UB/modroot/lib/modules/$ver" && -f "$UB/efi/BOOTX64.EFI" ]]; then
    echo "==> Ubuntu kernel $ver: already fetched"
    return 0
  fi
  echo "==> Fetching Ubuntu's signed kernel $ver, shim and GRUB (about 150 MB)"
  rm -rf "$UB"
  mkdir -p "$UB/dl" "$UB/x" "$UB/efi"
  # The first four are required. linux-modules-extra-* is a separate package on some Ubuntu releases and folded into
  # linux-modules-* on newer ones, so it is optional here (whatever exists is used).
  ( cd "$UB/dl" && apt-get download shim-signed grub-efi-amd64-signed "linux-image-$ver" "linux-modules-$ver" ) \
    || { echo "Download failed. Run: sudo apt-get update   (then ./build.sh again)"; rm -rf "$UB"; exit 1; }
  ( cd "$UB/dl" && apt-get download "linux-modules-extra-$ver" ) >/dev/null 2>&1 \
    || echo "    (no separate linux-modules-extra-$ver package on this Ubuntu: using the modules in linux-modules-$ver)"
  local deb
  for deb in "$UB"/dl/*.deb; do dpkg-deb -x "$deb" "$UB/x"; done

  local shim="" f
  for f in "$UB"/x/usr/lib/shim/shimx64.efi.signed.latest "$UB"/x/usr/lib/shim/shimx64.efi.signed; do
    [[ -f "$f" ]] && { shim="$f"; break; }
  done
  [[ -n "$shim" && -f "$UB/x/usr/lib/grub/x86_64-efi-signed/grubx64.efi.signed" && -f "$UB/x/boot/vmlinuz-$ver" ]] \
    || { echo "The downloaded Ubuntu packages do not have the files I expected."; rm -rf "$UB"; exit 1; }
  cp "$shim"                                                         "$UB/efi/BOOTX64.EFI"
  cp "$UB/x/usr/lib/grub/x86_64-efi-signed/grubx64.efi.signed"        "$UB/efi/grubx64.efi"
  [[ -f "$UB/x/usr/lib/shim/mmx64.efi" ]] && cp "$UB/x/usr/lib/shim/mmx64.efi" "$UB/efi/mmx64.efi"
  install -m 644 "$UB/x/boot/vmlinuz-$ver" "$OUT/vmlinuz-ubuntu"

  echo "==> Choosing the kernel drivers rybikOS needs"
  python3 -I tools/trim-modules.py "$UB/x/lib/modules/$ver" "$UB/modroot"
  echo "$ver" > "$UB/version"
  echo "$th" > "$UB/trimhash"
  rm -rf "$UB/x" "$UB/dl"
  echo "    -> $OUT/vmlinuz-ubuntu"
}

# A small ffmpeg (video/sound decoding for the browser and the media player), compiled once from source (~5-10 minutes).
media_bundle() {
  need make; need nasm; need pkg-config
  bash tools/build-ffmpeg.sh "$BUILD/mediaroot"
}

userland() {
  need gcc; need cpio
  check_flavor
  echo "==> Building userland"
  local rd="$BUILD/initramfs"
  rm -rf "$rd"
  mkdir -p "$rd"/{bin,dev,proc,sys,tmp,data,etc}

  gcc -static -Os -Wall -Wextra -o "$rd/init"      src/init.c
  gcc -static -Os -Wall -Wextra -o "$rd/bin/rmenu" src/rmenu.c
  gcc -static -Os -Wall -Wextra -o "$rd/bin/rsh"   src/rsh.c
  # the desktop is the one program where speed matters: -O2 instead of -Os
  gcc -static -O2 -Wall -Wextra -o "$rd/bin/rgui"  src/rgui.c -lm
  gcc -static -Os -Wall -Wextra -o "$rd/bin/rmod"  src/rmod.c
  gcc -static -O2 -Wall -Wextra -o "$rd/bin/rplay" src/rplay.c
  gcc -static -Os -Wall -Wextra -DBUILD_EPOCH="$(date +%s)" -o "$rd/bin/rnet" src/rnet.c
  # rfetch (web pages for the browser) needs the mbedTLS library; without it the build goes on, minus the browser
  if gcc -static -O2 -w -o "$rd/bin/rfetch" src/rfetch.c -lmbedtls -lmbedx509 -lmbedcrypto 2>/dev/null; then
    strip "$rd/bin/rfetch"
  else
    echo "    WARNING: could not build rfetch (apt install libmbedtls-dev, or ./build.sh deps): the browser will not load pages."
    rm -f "$rd/bin/rfetch"
  fi
  strip "$rd/init" "$rd/bin/rmenu" "$rd/bin/rsh" "$rd/bin/rgui" "$rd/bin/rnet" "$rd/bin/rmod" "$rd/bin/rplay"

  # Ubuntu kernel: its drivers are modules. They go into the initramfs, rmod loads them, /sbin/modprobe is rmod too.
  if [[ "$FLAVOR" == "ubuntu" ]]; then
    ubuntu_fetch
    mkdir -p "$rd/sbin" "$rd/lib"
    cp -a "$UB/modroot/lib/." "$rd/lib/"
    ln -s ../bin/rmod "$rd/sbin/modprobe"
  else
    rm -f "$rd/bin/rmod"
  fi

  echo "rybikos" > "$rd/etc/hostname"
  printf 'NAME="rybikOS"\nID=rybikos\nPRETTY_NAME="rybikOS 3.0"\n' > "$rd/etc/os-release"
  printf 'root:x:0:0:root:/data/home:/bin/rsh\n' > "$rd/etc/passwd"
  printf 'root:x:0:\n' > "$rd/etc/group"
  printf '127.0.0.1 localhost\n::1 localhost\n127.0.1.1 rybikos\n' > "$rd/etc/hosts"
  printf 'hosts: files dns\n' > "$rd/etc/nsswitch.conf"
  printf 'nameserver 1.1.1.1\n' > "$rd/etc/resolv.conf"
  mkdir -p "$rd/run"
  [[ -d "$BUILD/netroot" ]] || net_bundle
  cp -a "$BUILD/netroot/." "$rd/"

  if [[ "${NOPYTHON:-0}" != "1" ]]; then
    [[ -d "$BUILD/pyroot/usr/bin" ]] || python_bundle
    cp -a "$BUILD/pyroot/." "$rd/"
  else
    echo "    (NOPYTHON=1: building without Python)"
  fi

  if [[ "${NOMEDIA:-0}" != "1" ]]; then
    if [[ ! -x "$BUILD/mediaroot/bin/ffmpeg" ]]; then
      media_bundle || { echo "    WARNING: could not build ffmpeg: continuing without video/sound (see the message above)"; rm -rf "$BUILD/mediaroot"; }
    fi
    [[ -x "$BUILD/mediaroot/bin/ffmpeg" ]] && cp -a "$BUILD/mediaroot/." "$rd/"
  else
    echo "    (NOMEDIA=1: building without ffmpeg)"
  fi

  (cd "$rd" && find . | cpio -o -H newc --quiet | gzip -9 > "$OUT/initramfs.gz")
  echo "    -> $OUT/initramfs.gz ($(du -h "$OUT/initramfs.gz" | cut -f1))"
}

kernel() {
  check_flavor
  if [[ "$FLAVOR" == "ubuntu" ]]; then ubuntu_fetch; return; fi
  need curl; need make; need gcc; need flex; need bison
  echo "==> Building Linux kernel ${KERNEL_SERIES}.x"
  local major="${KERNEL_SERIES%%.*}"
  local base="https://cdn.kernel.org/pub/linux/kernel/v${major}.x"
  local tarball
  tarball="$(curl -fsSL "$base/" | grep -o "linux-${KERNEL_SERIES}\.[0-9]*\.tar\.xz" | sort -uV | tail -1)"
  [[ -n "$tarball" ]] || { echo "Could not find a ${KERNEL_SERIES}.x kernel at $base"; exit 1; }
  echo "    using $tarball"

  [[ -f "$BUILD/$tarball" ]] || curl -fL -o "$BUILD/$tarball" "$base/$tarball"
  local src="$BUILD/${tarball%.tar.xz}"
  [[ -d "$src" ]] || tar -xf "$BUILD/$tarball" -C "$BUILD"

  cd "$src"
  make defconfig
  # Everything rybikOS needs, built in (we boot from an initramfs, so no modules):
  #  - console, keyboards (PS/2 and USB), ELF programs, tmpfs
  #  - storage: SATA, NVMe, USB sticks, virtio (QEMU), GPT partitions, ext4 for the data partition
  scripts/config \
    -e BLK_DEV_INITRD -e DEVTMPFS -e DEVTMPFS_MOUNT -e TMPFS -e PROC_FS -e SYSFS \
    -e TTY -e UNIX98_PTYS -e BINFMT_ELF -e VT -e VT_CONSOLE -e FRAMEBUFFER_CONSOLE \
    -e SERIAL_8250 -e SERIAL_8250_CONSOLE \
    -e INPUT_KEYBOARD -e KEYBOARD_ATKBD -e HID -e HID_GENERIC -e USB_HID \
    -e SCSI -e BLK_DEV_SD -e ATA -e SATA_AHCI -e ATA_PIIX -e ATA_GENERIC \
    -e BLK_DEV_NVME -e VIRTIO_BLK -e VIRTIO_PCI \
    -e USB_SUPPORT -e USB -e USB_XHCI_HCD -e USB_XHCI_PCI -e USB_EHCI_HCD -e USB_EHCI_PCI \
    -e USB_OHCI_HCD -e USB_OHCI_PCI -e USB_UHCI_HCD -e USB_STORAGE \
    -e PARTITION_ADVANCED -e EFI_PARTITION -e MSDOS_PARTITION \
    -e EXT4_FS \
    -e EFI -e EFI_STUB -e FB -e FB_EFI -e SYSFB_SIMPLEFB -e DRM -e DRM_SIMPLEDRM -e DRM_FBDEV_EMULATION \
    -d DRM_I915 -d DRM_XE -d DRM_AMDGPU -d DRM_RADEON -d DRM_NOUVEAU -d DRM_VMWGFX -d DRM_QXL \
    -e FB_DEVICE -e FB_VESA \
    -e INPUT_EVDEV -e INPUT_MOUSE -e MOUSE_PS2 -e MOUSE_PS2_SYNAPTICS -e MOUSE_PS2_ELANTECH \
    -e MOUSE_PS2_ALPS -e MOUSE_PS2_LOGIPS2PP \
    -e HID_MULTITOUCH -e I2C -e I2C_HID -e I2C_HID_ACPI \
    -e MFD_INTEL_LPSS_PCI -e MFD_INTEL_LPSS_ACPI -e PINCTRL_INTEL \
    -e I2C_DESIGNWARE_CORE -e I2C_DESIGNWARE_PLATFORM -e I2C_DESIGNWARE_PCI -e I2C_I801 \
    -e E1000 -e E1000E -e IGB -e IGC -e R8169 -e VIRTIO_NET \
    -e NET -e INET -e PACKET -e UNIX -e NETDEVICES -e ETHERNET -e RFKILL \
    -e FW_LOADER -e FW_LOADER_COMPRESS -e FW_LOADER_COMPRESS_XZ -e FW_LOADER_COMPRESS_ZSTD \
    -e USB_NET_DRIVERS -e USB_USBNET -e USB_RTL8152 -e USB_NET_CDCETHER -e USB_NET_CDC_NCM -e USB_NET_RNDIS_HOST \
    -e USB_NET_AX8817X -e USB_NET_AX88179_178A -e USB_IPHETH \
    -e WIRELESS -e CFG80211 -e MAC80211 -d CFG80211_REQUIRE_SIGNED_REGDB -d CFG80211_CRDA_SUPPORT \
    -e WLAN -e WLAN_VENDOR_INTEL -e IWLWIFI -e IWLDVM -e IWLMVM \
    -e WLAN_VENDOR_ATH -e ATH9K -e ATH9K_HTC -e ATH10K -e ATH10K_PCI -e ATH11K -e ATH11K_PCI -e ATH12K \
    -e WLAN_VENDOR_REALTEK -e RTLWIFI -e RTL8192CE -e RTL8192SE -e RTL8192DE -e RTL8723AE -e RTL8723BE \
    -e RTL8188EE -e RTL8192EE -e RTL8821AE -e RTL8192CU -e RTL8XXXU \
    -e RTW88 -e RTW88_PCI -e RTW88_8822BE -e RTW88_8822CE -e RTW88_8723DE -e RTW88_8821CE \
    -e RTW88_USB -e RTW88_8822BU -e RTW88_8822CU -e RTW88_8723DU -e RTW88_8821CU \
    -e RTW89 -e RTW89_PCI -e RTW89_8851BE -e RTW89_8852AE -e RTW89_8852BE -e RTW89_8852BTE -e RTW89_8852CE -e RTW89_8922AE \
    -e WLAN_VENDOR_MEDIATEK -e MT76x2E -e MT7921E -e MT7921U -e MT7915E -e MT76x2U -e MT7601U \
    -e WLAN_VENDOR_BROADCOM -e BRCMFMAC -e BRCMFMAC_PCIE -e BRCMFMAC_USB \
    --set-str LOCALVERSION "-rybikos"
  # Screen output: the firmware's framebuffer (EFI GOP / simpledrm) is used for the text console.
  # Native GPU drivers are switched off on purpose: they need firmware files we don't ship and
  # can leave the screen black. Resolution is fixed, which is fine for a text console.
  make olddefconfig

  # olddefconfig silently drops options whose dependencies are not met, so check the result.
  echo "==> Checking kernel config"
  local bad=0 opt
  local required="FRAMEBUFFER_CONSOLE VT_CONSOLE EXT4_FS BLK_DEV_SD USB_STORAGE USB_XHCI_HCD \
             SATA_AHCI BLK_DEV_NVME EFI_PARTITION BLK_DEV_INITRD DEVTMPFS INPUT_EVDEV"
  # /dev/fb0 (needed by the desktop) is behind FB_DEVICE on newer kernels
  if grep -q "config FB_DEVICE" drivers/video/fbdev/core/Kconfig 2>/dev/null; then required="$required FB_DEVICE"; fi
  for opt in $required; do
    grep -q "^CONFIG_${opt}=y" .config || { echo "    MISSING: CONFIG_${opt}"; bad=1; }
  done
  # Pointing devices: the desktop still works with only a keyboard, so just warn.
  for opt in MOUSE_PS2 HID_MULTITOUCH I2C_HID_ACPI; do
    grep -q "^CONFIG_${opt}=y" .config || echo "    note: CONFIG_${opt} is not enabled (that kind of mouse/touchpad will not work)"
  done
  # Networking: not fatal (the desktop works without), but say so loudly.
  for opt in PACKET UNIX CFG80211 MAC80211 FW_LOADER RFKILL; do
    grep -q "^CONFIG_${opt}=y" .config || echo "    WARNING: CONFIG_${opt} is not enabled: networking/Wi-Fi will not work"
  done
  local wd=""
  for opt in IWLWIFI IWLMVM IWLDVM ATH9K ATH9K_HTC ATH10K_PCI ATH11K_PCI ATH12K RTLWIFI RTW88_PCI RTW88_USB RTW89_PCI RTL8XXXU \
             MT7921E MT7921U MT7915E MT76x2E BRCMFMAC; do
    grep -q "^CONFIG_${opt}=y" .config && wd="$wd $opt"
  done
  echo "    Wi-Fi drivers in this kernel:${wd:- NONE (check the Wi-Fi section of .config)}"
  grep -q "^CONFIG_FW_LOADER_COMPRESS_ZSTD=y" .config || echo "    WARNING: compressed firmware (.zst) cannot be loaded: Wi-Fi adapters that need firmware will not work"
  if ! grep -q "^CONFIG_DRM_SIMPLEDRM=y" .config && ! grep -q "^CONFIG_FB_EFI=y" .config; then
    echo "    MISSING: neither CONFIG_DRM_SIMPLEDRM nor CONFIG_FB_EFI is enabled: the screen would stay blank"
    bad=1
  fi
  if (( bad )); then
    echo "Kernel config is missing required options (see above). Stopping."
    echo "Send me this output and the file $PWD/.config and I will fix it."
    exit 1
  fi
  echo "    ok"

  make -j"$(nproc)" bzImage
  cp arch/x86/boot/bzImage "$OUT/vmlinuz"
  cd "$ROOT"
  echo "    -> $OUT/vmlinuz"
}

grub_cfg() {
  cat <<'EOF'
set timeout=3
set default=0

# Graphics mode for the desktop: GRUB picks the screen's native resolution and passes it on to the kernel.
if loadfont unicode ; then
  set gfxmode=auto
  insmod all_video
  insmod gfxterm
  terminal_output gfxterm
fi
set gfxpayload=keep

menuentry "rybikOS (desktop)" {
    linux /boot/vmlinuz nomodeset
    initrd /boot/initramfs.gz
}

menuentry "rybikOS (text menu instead of the desktop)" {
    linux /boot/vmlinuz nomodeset rybikos.text
    initrd /boot/initramfs.gz
}

menuentry "rybikOS (verbose boot messages, text menu)" {
    linux /boot/vmlinuz nomodeset loglevel=7 earlyprintk=efi rybikos.text
    initrd /boot/initramfs.gz
}
EOF
}

iso() {
  need grub-mkrescue
  check_flavor
  local kimg; kimg="$(kernel_file)"
  [[ -f "$kimg" && -f "$OUT/initramfs.gz" ]] || { echo "Run './build.sh kernel' and './build.sh userland' first."; exit 1; }
  echo "==> Making ISO (a CD image cannot save files: use 'img' + 'usb' for a saving USB stick)"
  local iso="$BUILD/iso"
  rm -rf "$iso"
  mkdir -p "$iso/boot/grub"
  cp "$kimg"             "$iso/boot/vmlinuz"
  cp "$OUT/initramfs.gz" "$iso/boot/initramfs.gz"
  grub_cfg > "$iso/boot/grub/grub.cfg"
  grub-mkrescue -o "$OUT/rybikOS.iso" "$iso"
  echo "    -> $OUT/rybikOS.iso"
}

# Builds out/rybikOS.img: a bootable GPT disk image (BIOS + UEFI) with a data partition.
img() {
  need losetup; need parted; need mkfs.vfat; need mkfs.ext4; need grub-install
  check_flavor
  local kimg; kimg="$(kernel_file)"
  [[ -f "$kimg" && -f "$OUT/initramfs.gz" ]] || { echo "Run './build.sh kernel' and './build.sh userland' first."; exit 1; }
  if [[ "$FLAVOR" == "ubuntu" ]]; then
    [[ -f "$UB/efi/BOOTX64.EFI" && -f "$UB/efi/grubx64.efi" ]] || { echo "Run './build.sh kernel' first (it fetches the signed boot loader)."; exit 1; }
  fi
  [[ $EUID -eq 0 ]] || { echo "img needs root (loop devices). Run: sudo ./build.sh img"; exit 1; }
  echo "==> Making disk image (${IMG_MB} MiB, $FLAVOR kernel)"
  local image="$OUT/rybikOS.img" mnt="$BUILD/mnt" dmnt="$BUILD/mnt-data" loop=""
  rm -f "$image"
  truncate -s "${IMG_MB}M" "$image"

  # p1: tiny BIOS boot partition (GRUB's core image lives here for legacy BIOS boot)
  # p2: EFI System Partition (FAT32) holding GRUB, the kernel and the initramfs
  # p3: ext4 data partition labeled rybikos-data: this is where your files are saved
  parted -s "$image" mklabel gpt \
    mkpart biosboot 1MiB 2MiB set 1 bios_grub on \
    mkpart rybikos-boot fat32 2MiB "$((2 + ESP_MB))MiB" set 2 esp on \
    mkpart "$DATA_LABEL" ext4 "$((2 + ESP_MB))MiB" 100%

  loop="$(losetup --find --show --partscan "$image")"
  cleanup() {
    umount "${mnt:-/nonexistent}" 2>/dev/null || true
    umount "${dmnt:-/nonexistent}" 2>/dev/null || true
    if [[ -n "${loop:-}" ]]; then losetup -d "$loop" 2>/dev/null || true; fi
  }
  trap cleanup EXIT
  udevadm settle 2>/dev/null || sleep 1

  mkfs.vfat -F 32 -n RYBIKOS "${loop}p2" >/dev/null
  mkfs.ext4 -q -F -L "$DATA_LABEL" "${loop}p3"

  mkdir -p "$mnt" "$dmnt"
  mount "${loop}p3" "$dmnt"
  mkdir -p "$dmnt/home"
  if [[ "${NOWIFI_FW:-0}" != "1" ]]; then
    echo "==> Copying Wi-Fi firmware to the data partition"
    copy_firmware "$dmnt/firmware"
  fi
  printf 'Welcome to rybikOS!\nFiles you save in this folder (/data/home) are kept on the drive.\n' > "$dmnt/home/README.txt"
  sync
  umount "$dmnt"

  mount "${loop}p2" "$mnt"
  mkdir -p "$mnt/boot/grub"
  cp "$kimg"             "$mnt/boot/vmlinuz"
  cp "$OUT/initramfs.gz" "$mnt/boot/initramfs.gz"
  grub_cfg > "$mnt/boot/grub/grub.cfg"

  # Legacy BIOS boot (no Secure Boot there)
  grub-install --target=i386-pc --boot-directory="$mnt/boot" --modules="part_gpt fat" "$loop"
  [[ -f /usr/share/grub/unicode.pf2 ]] && { mkdir -p "$mnt/boot/grub/fonts"; cp /usr/share/grub/unicode.pf2 "$mnt/boot/grub/fonts/"; }
  if [[ "$FLAVOR" == "ubuntu" ]]; then
    # UEFI with Secure Boot: shim (signed by Microsoft) -> GRUB (signed by Canonical) -> kernel (signed by Canonical).
    # The signed GRUB reads its menu from /EFI/ubuntu/grub.cfg on this partition.
    mkdir -p "$mnt/EFI/BOOT" "$mnt/EFI/ubuntu"
    cp "$UB/efi/BOOTX64.EFI" "$mnt/EFI/BOOT/BOOTX64.EFI"
    cp "$UB/efi/grubx64.efi" "$mnt/EFI/BOOT/grubx64.efi"
    cp "$UB/efi/grubx64.efi" "$mnt/EFI/ubuntu/grubx64.efi"
    [[ -f "$UB/efi/mmx64.efi" ]] && cp "$UB/efi/mmx64.efi" "$mnt/EFI/BOOT/mmx64.efi"
    { echo 'search --no-floppy --label --set=root RYBIKOS'; echo 'set prefix=($root)/boot/grub'; grub_cfg; } > "$mnt/EFI/ubuntu/grub.cfg"
    cp "$mnt/EFI/ubuntu/grub.cfg" "$mnt/EFI/BOOT/grub.cfg"
  else
    # UEFI boot: --removable puts GRUB at EFI/BOOT/BOOTX64.EFI so any PC finds it on the stick (Secure Boot must be off)
    grub-install --target=x86_64-efi --efi-directory="$mnt" --boot-directory="$mnt/boot" \
      --removable --no-nvram --modules="part_gpt fat"
  fi

  sync
  cleanup
  trap - EXIT
  echo "    -> $image"
  echo "    Write it to a USB stick with: sudo ./build.sh usb /dev/sdX"
}

# Writes out/rybikOS.img to a USB drive, with safety checks, then grows the data
# partition to fill the whole drive. ERASES the drive.
usb() {
  local dev="${1:-}"
  [[ -n "$dev" ]] || { echo "Usage: sudo ./build.sh usb /dev/sdX   (see 'lsblk' for your stick)"; exit 1; }
  [[ -f "$OUT/rybikOS.img" ]] || { echo "No $OUT/rybikOS.img yet. Run: sudo ./build.sh img"; exit 1; }
  [[ $EUID -eq 0 ]] || { echo "Needs root. Run: sudo ./build.sh usb $dev"; exit 1; }
  [[ -b "$dev" ]] || { echo "$dev is not a block device."; exit 1; }

  local name type
  name="$(basename "$dev")"
  type="$(lsblk -dno TYPE "$dev" 2>/dev/null || true)"
  [[ "$type" == "disk" ]] || { echo "$dev is not a whole disk (type: ${type:-unknown}). Use e.g. /dev/sdb, not /dev/sdb1."; exit 1; }

  # Refuse the disk that holds the running system or anything currently mounted.
  if lsblk -nro MOUNTPOINT "$dev" | grep -q '[^[:space:]]'; then
    echo "Refusing: $dev (or a partition on it) is mounted:"; lsblk -o NAME,SIZE,MOUNTPOINT "$dev"
    echo "Unmount it first if you are sure it is the right drive."; exit 1
  fi
  # Only removable drives unless explicitly overridden.
  if [[ "$(cat "/sys/block/$name/removable" 2>/dev/null || echo 0)" != "1" && "${FORCE:-0}" != "1" ]]; then
    echo "Refusing: $dev is not flagged as removable (it might be an internal disk)."
    echo "If you are absolutely sure, re-run with FORCE=1."; exit 1
  fi
  # The drive must be big enough for the image.
  local size img_size
  size="$(blockdev --getsize64 "$dev")"
  img_size="$(stat -c %s "$OUT/rybikOS.img")"
  (( size >= img_size )) || { echo "$dev is smaller than the image ($((img_size / 1048576)) MiB)."; exit 1; }

  echo "About to ERASE everything on:"
  lsblk -o NAME,SIZE,MODEL,TRAN "$dev"
  read -r -p "Type the device name ($dev) to confirm: " answer
  [[ "$answer" == "$dev" ]] || { echo "Cancelled."; exit 1; }

  dd if="$OUT/rybikOS.img" of="$dev" bs=4M conv=fsync status=progress
  sync

  # Grow the data partition (partition 3) to use the rest of the drive.
  local p3="${dev}3"
  [[ "$dev" =~ [0-9]$ ]] && p3="${dev}p3"
  echo "==> Growing the data partition to fill the drive"
  if command -v sgdisk >/dev/null && command -v parted >/dev/null && command -v resize2fs >/dev/null; then
    if sgdisk -e "$dev" >/dev/null 2>&1 \
       && parted -s "$dev" resizepart 3 100% \
       && { partprobe "$dev" 2>/dev/null || true; udevadm settle 2>/dev/null || sleep 2; } \
       && { e2fsck -fp "$p3" >/dev/null 2>&1 || [[ $? -le 1 ]]; } \
       && resize2fs "$p3" >/dev/null 2>&1; then
      echo "    done"
    else
      echo "    Could not grow the data partition; it will stay at about 700 MiB (still works)."
    fi
  else
    echo "    sgdisk/parted/resize2fs missing (run './build.sh deps'); data partition stays at about 700 MiB."
  fi
  sync

  echo "Done. Boot the PC from this USB drive (usually F12, F10, Esc or Del for the boot menu)."
  if [[ "$FLAVOR" == "ubuntu" ]]; then
    echo "Secure Boot can stay ON: the boot loader and kernel on this stick are signed."
  else
    echo "This stick uses a self-built kernel: if it doesn't appear on a UEFI PC, disable Secure Boot in the BIOS settings."
  fi
  echo "Always use 'Power off' or 'Reboot' in the rybikOS menu so your files are written safely."
}

# A small ext4 disk image for testing file saving in QEMU (no root needed).
test_disk() {
  need mkfs.ext4
  if [[ ! -f "$OUT/rybikos-data.img" ]]; then
    truncate -s 64M "$OUT/rybikos-data.img"
    mkfs.ext4 -q -F -L "$DATA_LABEL" "$OUT/rybikos-data.img"
  fi
}

run() {
  need qemu-system-x86_64; test_disk
  check_flavor
  qemu-system-x86_64 -m 512M -kernel "$(kernel_file)" -initrd "$OUT/initramfs.gz" \
    -drive file="$OUT/rybikos-data.img",format=raw \
    -nic user,model=virtio-net-pci \
    -append "console=ttyS0 quiet rybikos.text" -nographic
}

run_iso() {
  need qemu-system-x86_64; test_disk
  qemu-system-x86_64 -m 512M -cdrom "$OUT/rybikOS.iso" \
    -drive file="$OUT/rybikos-data.img",format=raw
}

run_img() {
  need qemu-system-x86_64
  qemu-system-x86_64 -m 512M -drive file="$OUT/rybikOS.img",format=raw
}

# Quick desktop test without building an image: direct kernel boot in a QEMU window.
# (vga=0x118 asks for a 1024x768 graphics mode; click in the window to capture the mouse, Ctrl+Alt+G releases it)
run_gui() {
  need qemu-system-x86_64; test_disk
  # Without KVM, QEMU emulates the CPU in software and the desktop feels slow no matter what we do.
  local accel=(-cpu max)
  if [[ -w /dev/kvm ]]; then
    accel=(-enable-kvm -cpu host)
    echo "(using KVM acceleration)"
  else
    echo "(no /dev/kvm: QEMU will be SLOW. The real USB boot is much faster than this window.)"
  fi
  check_flavor
  qemu-system-x86_64 -m 1G "${accel[@]}" -kernel "$(kernel_file)" -initrd "$OUT/initramfs.gz" \
    -drive file="$OUT/rybikos-data.img",format=raw \
    -nic user,model=virtio-net-pci \
    -append "vga=0x118 nomodeset" -vga std
}

case "${1:-all}" in
  deps)     deps ;;
  python)   python_bundle ;;
  net)      net_bundle ;;
  userland) userland ;;
  kernel)   kernel ;;
  iso)      iso ;;
  img)      img ;;
  usb)      usb "${2:-}" ;;
  run)      run ;;
  run-iso)  run_iso ;;
  run-img)  run_img ;;
  run-gui)  run_gui ;;
  all)      userland; kernel; iso
            echo; echo "Done. Try: ./build.sh run   or   ./build.sh run-iso"
            echo "To make a bootable USB stick that saves files: sudo ./build.sh img && sudo ./build.sh usb /dev/sdX" ;;
  *)        sed -n '2,26p' "$0"; exit 1 ;;
esac
