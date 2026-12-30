# rybikOS

A PC operating system in the Android style: the Linux kernel underneath, everything above it written from scratch.

| Layer | What it is |
|---|---|
| Kernel | Ubuntu's signed Linux kernel (default, works with Secure Boot ON) or your own build (`KERNEL_FLAVOR=own`); `./build.sh kernel` |
| Boot chain | Microsoft-signed `shim` > Canonical-signed GRUB > signed kernel (all downloaded from Ubuntu by `./build.sh`); `src/rmod.c` is the from-scratch module loader (USB, input and network drivers are modules) |
| `init` (PID 1) | `src/init.c`: mounts the system folders, finds and mounts the data partition, starts the menu, reaps orphan processes |
| Menu | `src/rmenu.c`: text menu (desktop, shell, notes, system info, reboot, power off); boot goes straight to the desktop, the menu is behind **Exit to text menu** |
| Desktop | `src/rgui.c` + `gui_*.h`: graphical desktop drawn straight to the framebuffer: taskbar, start menu, desktop icons, animated draggable windows, Notes, Code (Python), Files, Network (Wi-Fi), Browser, Paint, World clock, Settings, Calculator, Minesweeper, Snake, System info |
| Python, `wpa_supplicant`, CA certificates | Copied from the Linux you build on (`tools/bundle-python.sh`, `tools/bundle-net.sh`), trimmed and bundled into the image; not written from scratch |
| Network | `src/rnet.c`: background daemon started by `init`: brings up Ethernet and Wi-Fi, runs `wpa_supplicant`, does DHCP and DNS setup and sets the clock; `src/gui_net.h` is the Network app |
| Browser | `src/rfetch.c` (HTTP/HTTPS client, mbedTLS) + `src/gui_browser.h` (HTML parser, layout and the window) |
| Shell | `src/rsh.c`: command interpreter with `ls`, `cat`, `cp`, `ps`, `free`, quoting and `<` `>` `>>` redirection |
| C library | Not from scratch: programs are statically linked against the system libc |

## Quick start: a USB stick that boots and saves files

On Debian/Ubuntu (a VM or WSL2 is fine):

```
./build.sh deps                  # once (also installs wpa_supplicant, the Wi-Fi regulatory database, mbedTLS and linux-firmware)
./build.sh all                   # userland (bundles Python), downloads Ubuntu's signed kernel + boot loader, ISO
sudo ./build.sh img              # builds out/rybikOS.img (896 MiB, BIOS + UEFI incl. Secure Boot, with a data partition; also copies Wi-Fi firmware, see below)
sudo ./build.sh usb /dev/sdX     # writes it to the stick and grows the data partition (ERASES the stick)
```

**Updating from an older rybikOS:** run `./build.sh deps` again (new packages), then `./build.sh all`, `sudo ./build.sh img`
and flash the stick again. Flashing erases the stick, so copy anything you want to keep out of `/data/home` first.

Find the stick's name with `lsblk` and use the whole disk (`/dev/sdb`, not `/dev/sdb1`).
`usb` refuses mounted and non-removable disks and asks you to retype the device name.
In WSL, `usb` can't see USB sticks: copy `out/rybikOS.img` to Windows and flash it with balenaEtcher or Rufus (DD mode).

Then plug the stick in, open the PC's boot menu (F12, F10, Esc or Del at power-on) and pick the USB drive.
**Secure Boot can stay ON.** The stick boots through `shim` (signed by Microsoft), which starts GRUB and the kernel (both signed by
Canonical, Ubuntu's publisher), so nothing has to be changed in the BIOS. This needs an Ubuntu machine (WSL Ubuntu is fine) to
download those files. If the PC does not trust Microsoft's "UEFI CA" (rare; some locked-down or very new firmware), the stick is
simply not listed in the boot menu or shows a Secure Boot violation: then either enable the third-party/Microsoft CA option in
the BIOS, or turn Secure Boot off.
With `KERNEL_FLAVOR=own ./build.sh all` you can still build your own, unsigned kernel from kernel.org (Secure Boot must be OFF then).

## The desktop

The USB stick boots straight into the desktop. Boot menu entries (GRUB, 3 s timeout):
**rybikOS (desktop)** (default), **text menu instead of the desktop**, and **verbose boot messages** (use this one
if the screen stays blank: it shows what the kernel is doing).

- **F1** or the **Super/Windows key**, or click **rybikOS** in the taskbar: start menu
- Desktop icons open apps with one click. Windows fade in and out; drag by the title bar, double-click the title bar
  (or press the square button) to maximize.
- **Alt+Tab** switch window, **Alt+F4** close window, **F12** back to the text menu
- **Notes**: type, arrows/Home/End/PgUp/PgDn, mouse wheel, click to place the cursor, **Ctrl+S** saves
  (changes are also saved automatically when you switch files, close the window or leave the desktop)
- **Code (Python)**: an editor with syntax colors and auto-indent. **F5** (or Run) saves and runs your program;
  its output appears below, and when it asks for input (`input()`) type in the line at the bottom and press Enter.
  **Ctrl+C** or Stop ends it; **REPL** starts an interactive Python. Sample programs `hello.py`, `primes.py` and
  `guess.py` are created in your home folder the first time.
- **Files**: starts in your home folder and can browse the **whole system** (`Root`, `Home`, `Up`, `..`, a
  **Hidden** toggle). Double-click or Enter opens a file (`.py` in Code, others in Notes). **New**, **New .py** and
  **Folder+** ask for a name; **Rename** (or F2) renames the selected item, inside your home folder only. The path bar says `[yours]` or `[read-only]`:
  - **Delete, edit and new files work only inside your home folder** (`/data/home`). Everywhere else is read-only,
    so system files can't be damaged from the desktop. Symlinks and `..` can't be used to get out: paths are resolved first.
  - Deleting asks "Sure?" first; a folder is deleted with everything in it, and a symlink is removed without touching its target.
  - **New folders can be created anywhere** (you asked to be able to see and make folders everywhere), but a folder
    made outside home can't be deleted from the desktop afterwards.
  - Files outside home, and files larger than 64 KB, open read-only in Notes and Code.
- **Paint**: pen, eraser, line, rectangle, oval (outline or solid), flood fill, 16 colors, 7 brush sizes, 12 levels of
  undo (Ctrl+Z). Right click picks the color under the pointer. **Save** (Ctrl+S) writes a 24-bit `.bmp` into `~/Pictures`,
  **Open** (Ctrl+O) reads one back; double-clicking a `.bmp` in Files opens it in Paint. Keys: B pen, L line, R rect,
  O oval, F fill, E eraser, X solid/outline, [ and ] change the size.
- **Clock**: the date and time here in big letters, and the time, date and difference from your time in 20 places
  (Honolulu to Auckland, with daylight saving). A yellow dot means daytime there. Your own zone is chosen in Settings.
- **Settings**: theme color (6), animations on/off, time zone (the clock used to show UTC; it now follows the zone you
  pick, daylight saving included), 12/24-hour clock, pointer speed, reversed scrolling, and whether Files shows hidden
  files. Changes apply at once and are saved in `~/.config/rybikos.conf` (only when the stick has the data partition).
- **Network** (Wi-Fi): **Scan** lists networks with signal and security; click one and press **Connect**
  (open networks connect at once, WPA2/WPA3 ask for the password: 8-63 characters, **Tab** shows or hides it).
  Passwords are kept in `/data/wifi/wpa.conf` so the stick reconnects by itself. Ethernet and phone USB
  tethering need no setup: they get an address automatically. If no adapter shows up, press **Log**: it shows the
  network daemon's log and the kernel's Wi-Fi messages (driver and firmware errors).
- **Browser**: address bar (**Ctrl+L**), **Tab / Shift+Tab** to move between links and fields, **Enter** to follow,
  **Alt+Left / Alt+Right** or **Backspace** for back / forward, **F5** reload, **Esc** stop, **Ctrl+S** saves the page to
  `~/Downloads`. Typing text that isn't an address searches with DuckDuckGo. It shows text, headings, lists, tables,
  links and simple forms (GET only). There is **no JavaScript, no images and no CSS layout**, so modern
  sites look plain and some (web apps, logins, anything needing POST) won't work. Local files open with `file:///path`.
- **Calculator**: click the buttons or type, Enter or `=` evaluates. Supports `+ - * / % ^`, parentheses, `sqrt()`, `sin()`, `pi`, `ans`.
- **Minesweeper**: left click opens (click a number to open around it), right click or **Flag** mode places flags;
  arrows + Space/F work too. **Snake**: arrows or WASD, Space pauses; the best score is saved.
- **System info**: kernel, screen, memory, storage, saving state, input devices, and how long the last redraw took

Touchpads: tap to click, **two-finger drag scrolls**, **two-finger tap = right click** (flags in Minesweeper).
These touchpad gestures are tested only with simulated input, not on real hardware.

The keyboard works on its own. A mouse needs a USB or PS/2 mouse; touchpads are supported
(PS/2 and the I2C touchpads in most recent laptops) but this depends on your hardware: if the pointer
doesn't move, check **System info > Input** and use the keyboard.

If the desktop can't start (no framebuffer) or crashes, you land in the text menu.

### Speed

The screen is only redrawn where something changed, and only that part is copied to the framebuffer
(moving the mouse repaints about 400 pixels). In `./build.sh run-gui` the window is slow unless QEMU can use KVM
(`/dev/kvm`); that is QEMU, not the desktop. The real USB boot does not have this problem.

## Pictures, video and sound in the browser

The browser shows **pictures** (PNG, JPEG, GIF first frame, BMP; decoders written from scratch in `src/imgdec.h`, other
formats such as WebP go through ffmpeg) and plays **video and audio**: `<video>` and `<audio>` tags, direct links to
`.mp4 .webm .mkv .mp3 .ogg .flac .m3u8 ...`, and `file:` media from the Files app. Under every video there is a bar with
Play/Pause (also the Space key), a seek bar (click it), Vol- / Vol+ and Wide/Small. Playback is done by `rplay`, which runs a
small ffmpeg that `./build.sh userland` compiles the first time (5-10 minutes; `NOMEDIA=1` skips it).

What it **cannot** do: there is no JavaScript, so sites that play video through scripts (YouTube, Netflix, most news sites'
players) show a link instead of a player. Pages with a plain `<video src=...>` or a direct file link work.
Sound needs a sound driver for your hardware: Intel HD Audio and USB audio are included; very new laptops that use "SOF"
DSP audio may stay silent (video still plays). The status line under the video says when no sound device was found.

## How file saving works

The stick has three partitions: a tiny BIOS boot partition, a boot partition (GRUB, kernel, initramfs)
and an ext4 **data partition labeled `rybikos-data`**. At boot, `init` looks at every disk, finds the
partition with that label and mounts it on `/data`. Your home folder is `/data/home`.
The text menu and the desktop show `Saving: ON` when it worked.

- Everything under `/data` survives reboots. Everything else (the system itself lives in RAM) does not.
- Use **Power off** or **Reboot** (menu, desktop start menu, or the `poweroff`/`reboot` commands) so data is flushed.
- No data partition found (for example when booting the ISO)? rybikOS still runs, but shows `Saving: OFF`.

## How Wi-Fi works (and what can go wrong)

`rnet` finds every network interface, brings it up and starts `wpa_supplicant` for Wi-Fi ones. The common Wi-Fi drivers
(Intel iwlwifi, Atheros, Realtek rtlwifi/rtw88/rtw89, MediaTek, Broadcom `brcmfmac`) are kernel modules in the image. `rmod` loads
them only after the data partition is mounted and the firmware folder is set, so the firmware is always found.
Wi-Fi chips need **firmware files**: `sudo ./build.sh img` copies them from `/lib/firmware` of the build machine
(the `linux-firmware` package, about 200 MB) into `/data/firmware` on the data partition, and `rnet` points the kernel
there at boot and re-probes the devices. Set `NOWIFI_FW=1` to skip this (the image is then smaller, and there is no Wi-Fi,
only Ethernet / USB tethering).

- When the Network app says "No Wi-Fi adapter is available" it now lists what it found: whether the kernel has Wi-Fi
  support, the network cards on the PCI bus with their IDs and which driver took them (or "NO DRIVER"), USB adapters,
  whether `/data/firmware` exists, drivers that could not be loaded ("driver loader: ..."), and the last kernel messages about firmware. If you report a problem, send me
  that screen. `rnet` also tries again at 10, 30, 70, 130 and 250 seconds after boot (a driver that is still waiting for firmware is
  unbound and re-probed), because drivers can take about a minute to give up.
- If your adapter isn't listed by the **Network** app, press **Log** and look for lines about `firmware` or the driver name.
- Not supported: enterprise (802.1X) networks, WEP, hidden networks, captive-portal login pages.
- Wi-Fi chips whose drivers aren't in the list above (or that need an out-of-tree driver) won't work.
  USB tethering from a phone is the fallback.
- The clock is set over the network (SNTP) when the PC has no valid time, which HTTPS certificates need.

## Testing without a USB stick

```
./build.sh run        # kernel + initramfs in your terminal (text menu), with out/rybikos-data.img as the saved disk
./build.sh run-gui    # same, in a QEMU window with graphics: try the desktop (click to capture the mouse, Ctrl+Alt+G releases); uses KVM if available.
                      # QEMU gives the guest a wired network, so the Browser works there; there is no Wi-Fi in QEMU
./build.sh run-img    # boots rybikOS.img in a window (after 'sudo ./build.sh img')
```

## Current limits (where to take it next)

- US keyboard layout only, ASCII text only (no Polish letters yet; web pages and Wi-Fi names are shown with accents removed).
- Fixed screen resolution (the firmware's framebuffer); no GPU acceleration. The kernel's native GPU drivers
  are switched off on purpose because they need firmware files; add them later with the firmware.
- No sound. Wi-Fi and the browser have the limits listed above.
- **Not yet tested on real hardware by the author**: the kernel build with the new drivers, Wi-Fi association and DHCP on a real
  network, firmware loading, and browsing real websites were only tested against simulated parts (a fake `wpa_supplicant`,
  a fake DHCP server, a local web server). Expect to report bugs.
- No pipes, variables or scripting in `rsh`; no terminal window inside the desktop (use Code > REPL, or the text shell).
- Python can't install packages (no pip). Python needs about 1 GB of RAM to be comfortable: the whole system lives in RAM.
- Hardware support is what the shipped driver set covers (USB, SATA/NVMe, keyboards/touchpads, Ethernet, the Wi-Fi chips above);
  graphics drivers (i915, amdgpu...) are left out on purpose, the desktop uses the firmware's framebuffer.
- Under Secure Boot the kernel is in "lockdown" mode: that blocks raw memory/port access and unsigned modules, which rybikOS does not need.
- The boot partition is not encrypted.

## Layout

```
src/init.c        PID 1
src/rmod.c        module loader (also /sbin/modprobe)
tools/trim-modules.py   picks the kernel modules rybikOS needs out of Ubuntu's full set
src/rmenu.c       text menu
src/rgui.c        desktop core: drawing, windows, input, animations (build with -DRGUI_TEST for a headless, scriptable test build)
src/gui_editor.h  text editor + Notes
src/gui_code.h    Code (Python): runs programs, output pane, input line
src/gui_tools.h   Calculator, Minesweeper, Snake
src/gui_net.h     Network (Wi-Fi) app: talks to wpa_supplicant's control socket
src/gui_browser.h Browser: HTML parser, layout, forms, history
src/rnet.c        network daemon (interfaces, wpa_supplicant, DHCP, resolv.conf, SNTP)
src/rfetch.c      HTTP/HTTPS client used by the browser (static mbedTLS); src/urlutil.h: URL helpers
tools/bundle-python.sh   copies your Linux's Python into the image
tools/bundle-net.sh      copies wpa_supplicant (with its libraries), CA certificates and the regulatory database
src/rsh.c         shell and core commands
src/font8x16.h    embedded bitmap font (generated by tools/genfont.py from DejaVu Sans Mono)
tools/genfont.py  regenerates the font header
build.sh          build / run / USB helper
```

The font is derived from DejaVu Sans Mono, which is freely redistributable under the Bitstream Vera / DejaVu license.
