# Quill NTFS

Read **and write** NTFS drives on Apple silicon Macs, with no kernel extension,
no system extension, no FUSE, no restart and no trip to Recovery mode.

## How it works

```
 Finder / apps ─▶ macOS NFS client (built in) ─▶ private Unix socket ─▶ quillfs ─▶ /dev/rdiskN
                                                    NFSv3 server + libntfs-3g
```

* **libntfs-3g** (the engine behind ntfs-3g and the ancestor of Tuxera's driver) does all
  on-disk work. Nothing here re-implements NTFS write logic.
* `quillfs` wraps it in a small NFSv3 server on a `0600` Unix domain socket and asks the
  stock `mount_nfs` to mount it, so the volume is a real mount in `/Volumes` and Finder.
* Root is needed only to `open()` a physical disk. The process drops to your user
  *before* parsing a single byte of the volume.

| Piece | Path |
|---|---|
| Engine (C) | `engine/` – `qio` raw-device I/O, `qvol` file-system ops, `nfs3` server, `da` DiskArbitration daemon, `main` CLI |
| App (SwiftUI menu bar) | `app/` |
| Scripts | `scripts/build-vendor.sh`, `build-app.sh`, `install-daemon.sh`, `uninstall-daemon.sh` |
| Tests | `tests/run.sh` (54 end-to-end checks on a scratch image; never touches a real disk) |

## Build

```bash
make vendor   # fetch (checksum-verified) and build libntfs-3g + ntfsprogs
make          # build/quillfs
make test
make app      # dist/Quill NTFS.app
```

## Use

* **App:** open *Quill NTFS*, pick a drive, *Mount → Read & write*. Turn on *Mount NTFS drives
  automatically* to install the launchd helper (one password prompt, no restart).
* **CLI:** `sudo build/quillfs mount /dev/disk4s1`, `quillfs list`, eject from Finder or `umount`.
* Format / repair / rename with the bundled ntfsprogs: `mkntfs`, `ntfsfix`, `ntfslabel`.

## Behaviour worth knowing

* Windows-reserved characters (`: * ? " < > |`, trailing dot/space) are stored with the same
  private-use mapping as macOS SMB, so names stay valid on Windows and round-trip on the Mac.
* Names are case-insensitive, case-preserving, stored NFC.
* Extended attributes / Finder info: macOS would create `._name` files over NFS; Quill stores
  them as the named stream `name:AppleDouble` instead, so nothing litters the drive.
* Hibernated Windows / Fast Startup → mounted **read-only** (writing would corrupt it). Shut
  Windows down with `shutdown /s /f /t 0`.
* If Quill cannot serve a volume, the daemon hands it back to macOS's read-only driver.
* Symlinks are written as WSL-style reparse points; junctions and Windows symlinks are read.
* Not supported: EFS-encrypted files (refused), NTFS ACL editing, device nodes.
* Another NTFS driver (Paragon, Tuxera) will compete for the same disks; run one at a time.

## License

GPL-2.0-or-later, because it links libntfs-3g. © 2026 Perseus Sepahi.
