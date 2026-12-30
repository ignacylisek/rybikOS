#!/usr/bin/env python3
"""Pick the kernel modules rybikOS needs out of Ubuntu's full module tree.

usage: trim-modules.py FULL_MODULES_DIR OUT_ROOT

FULL_MODULES_DIR is .../lib/modules/<release> (from the linux-modules and linux-modules-extra packages).
The picked modules (plus everything they depend on) are copied to OUT_ROOT/lib/modules/<release>, and
depmod is run there so modules.dep / modules.alias match what is really shipped.

What is picked: USB, storage, keyboard/mouse/touchpad, Ethernet and Wi-Fi drivers and the crypto they use.
NOT picked on purpose: graphics drivers (i915, amdgpu, nouveau...). They can blank the screen when their
firmware is missing; the desktop draws on the firmware's framebuffer instead, which works everywhere.
"""
import os
import shutil
import subprocess
import sys

# directories below kernel/. TREE: everything below it. EXACT: only the files directly in it.
TREE = [
    "drivers/usb/host", "drivers/usb/storage", "drivers/usb/common", "drivers/usb/core",
    "drivers/ata", "drivers/nvme", "drivers/block", "drivers/virtio",
    "drivers/hid", "drivers/input/keyboard", "drivers/input/mouse", "drivers/input/serio",
    "drivers/i2c", "drivers/pinctrl", "drivers/mfd",
    "drivers/net/phy", "drivers/net/mdio", "drivers/net/usb",
    "drivers/net/ethernet/intel", "drivers/net/ethernet/realtek", "drivers/net/ethernet/broadcom",
    "drivers/net/ethernet/atheros", "drivers/net/ethernet/qualcomm", "drivers/net/ethernet/amd",
    "drivers/net/ethernet/aquantia", "drivers/net/ethernet/marvell", "drivers/net/ethernet/nvidia",
    "drivers/net/ethernet/via", "drivers/net/ethernet/sis", "drivers/net/ethernet/stmicro",
    "drivers/net/ethernet/smsc", "drivers/net/ethernet/8390", "drivers/net/ethernet/dec",
    "drivers/net/wireless/intel", "drivers/net/wireless/realtek", "drivers/net/wireless/ath",
    "drivers/net/wireless/mediatek", "drivers/net/wireless/broadcom", "drivers/net/wireless/ralink",
    "drivers/net/wireless/marvell", "drivers/net/wireless/zydas", "drivers/net/wireless/microchip",
    "net/wireless", "net/mac80211", "net/rfkill",
    "crypto", "arch/x86/crypto", "lib",
    # sound (the media player and the browser), best effort: Intel HD Audio, USB audio, virtual (QEMU)
    "sound/core", "sound/hda", "sound/pci/hda", "sound/usb", "sound/i2c", "sound/virtio",
    # Bluetooth (adapters and the stack)
    "drivers/bluetooth", "net/bluetooth",
    # touchpads and keyboards of laptops: I2C-HID needs GPIO/ACPI/DMA helpers, Synaptics RMI4, laptop buttons
    "drivers/gpio", "drivers/dma", "drivers/acpi", "drivers/input/rmi4", "drivers/input/misc",
    "drivers/platform/x86", "drivers/usb/typec", "drivers/usb/serial",
]
EXACT = ["drivers/net", "drivers/net/wireless", "drivers/input", "sound"]
# never, even if something above would pick it (data-centre cards, simulators)
SKIP = ("mac80211_hwsim", "/ethernet/intel/ice/", "/ethernet/intel/ixgbe", "/ethernet/intel/i40e",
        "/ethernet/intel/igb/", "/ethernet/intel/fm10k", "/ethernet/broadcom/bnx2x", "/ethernet/broadcom/bnxt",
        "/ethernet/broadcom/genet", "/ethernet/marvell/octeon", "/ethernet/marvell/prestera")


def wanted(rel):
    directory = os.path.dirname(rel)
    if any(s in "/" + rel for s in SKIP):
        return False
    if directory in EXACT:
        return True
    return any(directory == t or directory.startswith(t + "/") for t in TREE)


def main():
    full, out = sys.argv[1], sys.argv[2]
    full = os.path.abspath(full)
    release = os.path.basename(full)
    dest = os.path.join(out, "lib", "modules", release)

    # depmod over the full tree gives the dependency table we need for the closure
    subprocess.run(["depmod", "-b", os.path.dirname(os.path.dirname(os.path.dirname(full))), release],
                   check=True)

    deps = {}
    with open(os.path.join(full, "modules.dep")) as f:
        for line in f:
            if ":" not in line:
                continue
            mod, rest = line.rstrip("\n").split(":", 1)
            deps[mod] = rest.split()

    chosen = set()
    for mod in deps:
        rel = mod[len("kernel/"):] if mod.startswith("kernel/") else mod
        if wanted(rel):
            chosen.add(mod)

    # add what the chosen modules depend on, whatever directory it is in
    todo = list(chosen)
    while todo:
        m = todo.pop()
        for d in deps.get(m, []):
            if d not in chosen:
                chosen.add(d)
                todo.append(d)

    if os.path.isdir(dest):
        shutil.rmtree(dest)
    os.makedirs(dest)
    total = 0
    for m in sorted(chosen):
        src = os.path.join(full, m)
        dst = os.path.join(dest, m)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(src, dst)
        total += os.path.getsize(src)
    for extra in ("modules.builtin", "modules.builtin.modinfo", "modules.order"):
        if os.path.exists(os.path.join(full, extra)):
            shutil.copy2(os.path.join(full, extra), os.path.join(dest, extra))

    subprocess.run(["depmod", "-b", out, release], check=True)
    # the tables are all rmod reads; the binary indexes are not needed
    for name in os.listdir(dest):
        if name.endswith(".bin") or name in ("modules.order", "modules.builtin.modinfo", "modules.builtin.alias.bin"):
            os.remove(os.path.join(dest, name))
    print("    %d modules, %.1f MB (%s)" % (len(chosen), total / 1e6, release))


if __name__ == "__main__":
    main()
