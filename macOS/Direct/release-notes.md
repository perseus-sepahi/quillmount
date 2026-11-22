First public release, as a **beta**.

Quillmount reads and writes Windows (NTFS) drives on Apple silicon Macs, with no kernel extension, no system extension, no macFUSE and no restart.

## Install

1. Download `Quillmount.dmg` below and open it.
2. Drag **Quillmount** to **Applications**, then open it. It lives in the menu bar.
3. Click the menu bar icon, pick a drive and choose **Mount ▸ Read & write**. macOS asks for your password once so Quillmount can open the disk.
4. Optional: turn on **Mount NTFS drives automatically** to mount drives as you plug them in.

## Requirements

Apple silicon Mac, macOS 13 or later (tested on macOS 27). Signed with Developer ID and notarized by Apple.

## Before you start

- This is a beta. Keep a backup of anything important on a drive before writing to it, and mount it read-only if unsure.
- Use one NTFS driver at a time: turn off automatic mounting in any other NTFS driver first.
- A drive that Windows left hibernated (Fast Startup) opens read-only. Shut Windows down fully with `shutdown /s /f /t 0`.

## Free and open source

Quillmount is free, with no trial or paid tier, under the GNU GPL (version 2 or later). `ntfs-3g_ntfsprogs-2022.10.3.tgz` is the unmodified source of the ntfs-3g library and tools that Quillmount includes.

`Quillmount.dmg` SHA-256: `b7ef28e6e65b277082824bd32a01b4564511995b77d66182cebf6a512e45b986`
