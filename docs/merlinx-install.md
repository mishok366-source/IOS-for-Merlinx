# Installing HakiOS on Xiaomi Redmi Note 9 (`merlinx`)

Complete guide to building and installing HakiOS (XNU 8796.121.2 / iOS 16.5) on the **Xiaomi Redmi Note 9 (`merlinx`, MediaTek Helio G85 MT6768, 3 GB / 4 GB RAM, 64 GB / 128 GB eMMC)** with on-eMMC `xnusys` (4.0 GiB) and persistent `iosdata` (`ext2`, auto-sized).

> [!WARNING]
> **ALL DATA ON YOUR PHONE WILL BE LOST.** Installing HakiOS completely deletes Android's `super`, `cache`, and `userdata` partitions and replaces them with `iosdata` (`ext2`) + `xnusys`. No backup is made.

## Automated Installer (Recommended)

Boot your `merlinx` into **any modern custom recovery with root ADB** (TWRP, OrangeFox, PitchBlack, SHRP, Lineage Recovery, etc.), connect USB, and run:
```bash
./setup-merlinx.sh
```
The ASCII TUI installer checks your host tools and recovery connection, guides you if anything is missing, fetches iOS 16.5, builds XNU/Mesa/userland/`boot-ios.img`, repartitions, formats `ext2`, and flashes the device.

---

## 1. Current Status (`merlinx`)

See the [feature support and known limitations](../README.md#hardware--feature-support) in the main README for the current, tested status. In particular, the battery may discharge while connected to USB, the physical backlight may remain on when the screen is locked, storage reporting and Files locations are incomplete, and the clock may start at the Unix epoch.

The installer includes the repository's CONNSYS radio firmware and builds Mesa with Panfrost. It checks that the radio files and GPU libraries are present in the boot filesystem before flashing. Some devices have shown a black home screen; graphics and wallpaper behavior are still being investigated.

---

## 2. Requirements

### Device
- Xiaomi Redmi Note 9 (`merlinx`, MT6768, 64 GB / 128 GB eMMC, 3 GB / 4 GB RAM — both auto-detected)
- Unlocked bootloader
- **TWRP recovery** flashed to `recovery` (`mmcblk0p1`)

### Host (Linux x86_64)
- `adb`, `fastboot`, `python3` (with `venv`), `git`, `curl`, `tar`, `xz`, `make`, `cc`, `clang`, `lld` (or run `./tools/get-zig.sh`), `flex`, `bison`, `m4`, `perl`, `autoconf`, `automake`, `meson`, `ninja`, `llvm-ar`, `7zz`/`7z`
- Optional for the full wallpaper collection: `heif-convert`, Pillow, and NumPy. A fallback wallpaper is included without them.
- **Theos** (`$THEOS`, default `~/theos`) with its Linux toolchain (`toolchain/linux/iphone`) and `sdks/iPhoneOS16.5.sdk`
- `ldid` in the standard Theos Linux toolchain or on `PATH` (or `LDID` set to a compatible signer), required to sign the keybag helper. A signing failure stops the installer before an image is flashed.
- Optional for USB tools on host: `usbmuxd` and `libimobiledevice` (`idevice_id`, `idevicepair`, `ideviceinfo`, `idevicediagnostics`)
- iOS 16.5 components (downloaded automatically from Apple via `./ios165/fetch.sh`) to generate `userland/root.apfs` and `userland/system.apfs` (`xnusys`) — no Apple binaries are included in this repo
- `prebuilt/loader.efi` (included in this repo) and a stock `merlinx` `boot.img` (used as the Android boot container for `tools/chainboot.py` — pull it from your phone in TWRP before flashing: `adb shell dd if=/dev/block/by-name/boot of=/tmp/stock_boot.img && adb pull /tmp/stock_boot.img`)

---

## 3. Partition Layout (`mmcblk0`)

`tools/install-merlinx.sh --repartition` reads the GPT and detects the eMMC size and replaces Android `super`, `cache`, and `userdata` with `iosdata` + `xnusys` (example below is the 64 GB layout; on 128 GB, `iosdata` expands to ~110 GiB and `xnusys` sits at the end of the disk):

| Partition | Name | Sectors (512B, 64 GB) | Size | Purpose |
|---|---|---|---|---|
| `p1` | `recovery` | stock | stock | TWRP (keep!) |
| `p33` | `boot` | stock | 64 MiB | HakiOS `boot.img` (`mtkloader` + `payload.bin`) |
| `p43` | `iosdata` | `4767744 .. 113631295` | ~51.9 GiB (64 GB) / ~110 GiB (128 GB) | `ext2` (`-b 4096 -L iosdata`), mounted at `/private/var` |
| `p48` | `xnusys` | `113631296 .. 122021887` | 4.0 GiB | iOS 16.5 APFS rootfs (`/dev/emmc0`, read-only) |

All bootloader, TEE, modem/NV, and firmware partitions (`preloader`, `lk`, `tee`, `nvram`, `persist`, etc.) are untouched.

---

## 4. Building from Source

### A. Fetch iOS 16.5 (20F66) from Apple's IPSW
```bash
cd hakios
./ios165/fetch.sh
```
This downloads and extracts the iOS 16.5 rootfs, cryptexes, and `dyld_shared_cache` into `ios165/` (resumable if interrupted).

### B. Apply XNU patches, set up `xnu-deps`, & build the kernel
> [!IMPORTANT]
> `xnu/files/...` are copied (not symlinked) into `xnu-src/xnu-8796.121.2/`. Whenever you edit files under `xnu/files/`, copy them into `xnu-src/xnu-8796.121.2/` (or run `./xnu/apply.sh`) before building.

```bash
cd hakios
./xnu/apply.sh          # fetches Apple's xnu-8796.121.2 and applies redwood.patch + xnu/files/
./xnu-deps/setup.sh     # fetches/builds SDK, AvailabilityVersions, libdispatch, libpthread, host tools
./xnu-build.sh -j8 -k
```

### C. Build Mesa Panfrost (`libOSMesa.8.dylib` for `GL=1`)
```bash
cd hakios
DRIVERS="softpipe,panfrost" bash tools/mk-mesa.sh
```

### D. Build userland (`root.apfs` + `system.apfs` for `xnusys`)
```bash
cd hakios/userland
DRIVERS="softpipe,panfrost" GL=1 WIFID=1 RC=rc.launchd.aks \
  MORE_JOBS="com.apple.bluetoothd com.apple.BlueTool com.apple.tccd com.apple.mobile.keybagd com.apple.nanoregistryd com.apple.nanoprefsyncd com.apple.mediaserverd com.apple.mobile.lockdown com.apple.timed" \
  OSLOG="" \
  bash build.sh
```
This builds **both**:
- `userland/root.apfs` (init, launchd jobs, shims — embedded in `boot.img`)
- `userland/system.apfs` (the 4 GiB-compatible APFS iOS system image to flash to `xnusys`)

### E. Build `payload.bin`, `mtkloader.bin`, and `boot-ios.img`
```bash
cd hakios
python3 xnuloader/mkpayload.py \
  -o payload.bin \
  kernel=xnu-src/xnu-8796.121.2/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837 \
  loader=prebuilt/loader.efi \
  ramdisk=userland/root.apfs

bash mtkloader/build.sh \
  -DXNU_CORES=8 -DXNU_VERBOSE=0 \
  -D'XNU_EXTRA_ARGS="cpus=8 small_cores_after=0 buttons=2 mtk_cpufreq=3 a75_mhz=2000 a55_mhz=1800 mali=1 mali_mhz=1050 fbscale=2 fbfit=1 fb_filter=0 fb_threads=4 fb_flip=1 fb_beat=0 vblur=0 aks_keys=1 mtkbatt=1 connsys_step=17 connsys_bt=2 touchscreen=3 touch_poll_us=2000 mtkcam_skel=1 mtk_usb=1"'

python3 tools/chainboot.py \
  stock_boot.img \
  mtkloader/mtkloader.bin \
  boot-ios.img \
  payload.bin
```
*(To build a RAM-only `/private/var` image for faster ~2 min non-persistent boots, add `no_ext2=1` to `XNU_EXTRA_ARGS`.)*

---

## 5. Installing onto `merlinx` (via TWRP)

Boot the phone into **TWRP**, connect USB, and run `tools/install-merlinx.sh`:

### First-time install (repartition + format `iosdata` + flash `xnusys` + flash `boot`)
```bash
bash tools/install-merlinx.sh \
  --repartition \
  --format-iosdata \
  --xnusys userland/system.apfs \
  --boot boot-ios.img \
  --reboot
```

### Updating only the kernel / `boot.img` (keeps existing `iosdata` & `xnusys`)
```bash
bash tools/install-merlinx.sh --boot boot-ios.img --reboot
```

### Wiping & reformatting `iosdata` only
```bash
bash tools/install-merlinx.sh --format-iosdata --boot boot-ios.img --reboot
```

---

## 6. Packages (Sileo) and `.ipa` files

The userland image built by CI carries a rootless Procursus bootstrap with **Sileo** (in
`/Applications`) and **ElleKit**, and the kernel's AMFI is a stub, so unsigned and decrypted
applications run.

**Packages persist.** The prefix (`/var/jb`, a link into `/private/preboot/jb-rw`) is a memory
filesystem, so `/var/jb/usr/local/bin/jb-save` copies it onto `iosdata`
(`/private/var/jb-store`) — after every `dpkg` run (apt hook) and every two minutes
(`com.redwood.jbsave`) — and `init` lays that copy over the fresh graft at the next boot.
Removing `/private/var/jb-store` (or its `.redwood-graft` marker) from TWRP makes the next boot
start from the image's own prefix again.

**Installing `.ipa` files** (decrypted ones only: App Store downloads are FairPlay-encrypted and
cannot run without FairPlay/SEP, which this port does not have):

```bash
# in TWRP, with the phone's data volume mounted
adb shell "mkdir -p /tmp/ios && mount -t ext2 /dev/block/by-name/iosdata /tmp/ios && mkdir -p /tmp/ios/ipa"
adb push MyApp.ipa /tmp/ios/ipa/
adb shell "umount /tmp/ios && sync"
```

After the reboot, `com.redwood.ipa` runs `/var/jb/usr/local/bin/ipa-install` every minute: the
bundle is unpacked into `/var/jb/Applications`, registered with `uicache`, and the file is renamed
`.installed`. What it did is in `/var/jb/var/log/ipa-install.log`. Files left in
`/var/mobile/Downloads` or `/var/mobile/Media/Downloads` are taken as well.

**Screen backlight.** With the boot argument `backlight=1` (the CI build sets it) the kernel
probes the panel's backlight controller on I2C0 (LM3697 at `0x36` or KTD3137 at `0x37`, whichever
the board has), and turns the light off when the display sleeps and on when it wakes
(`kFBMethodRequestPowerChange`). `backlight=2` probes and logs but never turns the light off;
`bl_level=1..255` is the brightness used when waking (default 255). `sysctl kern.redwood_backlight`
(0 off, 1..255 on) changes it at run time, and every line it logs is prefixed `backlight:` in
`pstore`.

**Not available:** the App Store, Apple ID/iCloud, Siri and the other Apple online services. They
need Apple's servers and FairPlay, an Apple ID with two-factor authentication, and — for Siri — a
working microphone and audio input, none of which this port has.

## 7. Troubleshooting & Logs

- Boot into TWRP (`Vol+ + Power`) and pull kernel/bootloader logs from `pstore`:
  ```bash
  adb pull /sys/fs/pstore/console-ramoops-2
  adb pull /sys/fs/pstore/pmsg-ramoops-0
  ```
- Inspect or repair `/private/var` (`iosdata`) offline in TWRP (for example after a forced `Vol+ + Power` reboot):
  ```bash
  adb shell "e2fsck -y /dev/block/by-name/iosdata"
  adb shell "mkdir -p /tmp/ios && mount -t ext2 -o ro /dev/block/by-name/iosdata /tmp/ios && ls -la /tmp/ios; umount /tmp/ios"
  ```
- Prefer `idevicediagnostics restart` over USB for clean warm reboots (`TOPRGU_SWRST`) so `ext2` stays clean.
- See [merlinx-bringup-notes.md](merlinx-bringup-notes.md) for full technical details of all kernel, eMMC, `ext2`, Mali, CONNSYS, and camera fixes.
