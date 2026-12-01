<p align="center"><img src="docs/icon.png" width="128" alt="Quillmount icon"></p>

# Quillmount

Read **and write** Windows (NTFS) drives on Apple silicon Macs, with no kernel
extension, no system extension, no macFUSE, no trip to Recovery mode and no
restart. Free and open source.

<p align="center"><img src="docs/panel-dark.png" width="420" alt="The Quillmount menu bar panel"></p>

**[Download Quillmount](https://github.com/perseus-sepahi/quillmount/releases/latest/download/Quillmount.dmg)**
(Apple silicon, macOS 13 or later, tested on macOS 27; signed and notarized) ·
[Website](https://perseus-sepahi.github.io/software/quillmount/) ·
[Support](https://perseus-sepahi.github.io/software/quillmount/support/) ·
[Privacy](https://perseus-sepahi.github.io/software/quillmount/privacy/)

> **Beta.** Quillmount has been tested heavily on disk images but not yet on
> many real drives. Keep a backup of anything important before writing to a
> drive, and mount it read-only if unsure.

## Install

Open `Quillmount.dmg`, drag Quillmount to Applications and open it. It lives in
the menu bar. Click it, pick a drive and choose **Mount ▸ Read & write**; macOS
asks for your password once so Quillmount can open the disk. Turn on **Mount
NTFS drives automatically** to have drives mount as you plug them in.

## How it works

```
 Finder / apps ─▶ macOS NFS client (built in) ─▶ private Unix socket ─▶ quillmount ─▶ /dev/rdiskN
                                                    NFSv3 server + libntfs-3g
```

* **libntfs-3g**, the engine behind ntfs-3g, does all the on-disk work.
  Nothing here re-implements NTFS write logic.
* `quillmount` wraps it in a small NFSv3 server on a `0600` Unix domain socket and
  asks the stock `mount_nfs` to mount it, so the volume is a real mount in
  `/Volumes` and Finder.
* Root is needed only to `open()` a physical disk. The process drops to your user
  *before* parsing a single byte of the volume.

| Piece | Path |
|---|---|
| Engine (C) | `engine/`: `qio` raw-device I/O, `qvol` file-system operations, `nfs3` server, `da` DiskArbitration daemon, `main` command line |
| App (SwiftUI menu bar) | `app/` |
| Scripts | `scripts/build-vendor.sh`, `build-app.sh`, `release.sh`, `install-daemon.sh`, `uninstall-daemon.sh` |
| Tests | `tests/run.sh`: 57 end-to-end checks on a scratch image; never touches a real disk |

## Build from source

```bash
make vendor   # fetch (checksum-verified) and build libntfs-3g + ntfsprogs
make          # build/quillmount
make test
make app      # dist/Quillmount.app (ad-hoc signed)
make release  # Developer ID signed, notarized macOS/Direct/Quillmount.dmg
```

Command line: `sudo build/quillmount mount /dev/disk4s1`, `quillmount list`,
eject from Finder or with `umount`.

## Behaviour worth knowing

* Characters Windows forbids in names (`: * ? " < > |`, a trailing dot or space)
  are stored with the same private-use mapping the macOS SMB client uses, so
  names stay valid on Windows and look unchanged on the Mac.
* Names are case-insensitive and case-preserving, stored precomposed (NFC).
* Over NFS macOS would create `._name` files for extended attributes and Finder
  info; Quillmount stores them as the named stream `name:AppleDouble` instead,
  so nothing litters the drive.
* A drive left hibernated by Windows (Fast Startup) is mounted **read-only**,
  because writing would damage it. Shut Windows down with `shutdown /s /f /t 0`.
* If Quillmount cannot serve a volume, the helper hands it back to macOS's
  read-only driver.
* Symlinks are written as WSL-style reparse points; junctions and Windows
  symlinks are read.
* Not supported: EFS-encrypted files (refused), editing NTFS permissions,
  device nodes, formatting from the app.
* Run only one NTFS driver at a time.

## Privacy

No accounts, no analytics, no internet connections. See the
[privacy policy](https://perseus-sepahi.github.io/software/quillmount/privacy/).

## Licence

GPL-2.0-or-later, because it links libntfs-3g; see `LICENSE` and
`THIRD-PARTY-NOTICES.md`. © 2026 Perseus Sepahi.

NTFS and Windows are trademarks of Microsoft Corporation. Quillmount is not
affiliated with Microsoft.
