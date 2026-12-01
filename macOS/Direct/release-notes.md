A bug-fix update to the **beta**. Everyone on 1.0.0 should update.

## Fixed

- **Moving a folder into one of its own subfolders could make it disappear.** The move was accepted and the folder was left detached from the drive, unreachable from the Mac and from Windows until `chkdsk`. Quillmount now refuses the move, as every other file system does.
- **A drive with a crafted name could run commands when you mounted it.** The drive's name was placed into the password prompt without escaping. It is now treated as plain text. A drive whose name contains quotation marks also mounts correctly now.
- **A file planted in `/tmp` could be altered with administrator rights.** The mount log no longer follows symbolic links or takes over a file it did not create.

## If you use "Mount NTFS drives automatically"

The automatic-mount helper is a separate copy of Quillmount and is not replaced when you update the app. After updating, open the menu bar panel and click **Update helper** (or turn automatic mounting off and on). This asks for your password and ejects any mounted NTFS drives while it updates.

## Install or update

1. Download `Quillmount.dmg` below and open it.
2. Drag **Quillmount** to **Applications** (replace the old copy), then open it. It lives in the menu bar.
3. Click the menu bar icon, pick a drive and choose **Mount ▸ Read & write**. macOS asks for your password so Quillmount can open the disk.

## Requirements

Apple silicon Mac, macOS 13 or later (tested on macOS 27). Signed with Developer ID and notarized by Apple.

## Before you start

- This is a beta. Keep a backup of anything important on a drive before writing to it, and mount it read-only if unsure.
- Use one NTFS driver at a time. If another NTFS driver (such as Paragon NTFS for Mac) has a drive mounted, **Take over** reports that files on it are in use: quit the other driver first.
- A drive that Windows left hibernated (Fast Startup) opens read-only. Shut Windows down fully with `shutdown /s /f /t 0`.

## Free and open source

Quillmount is free, with no trial or paid tier, under the GNU GPL (version 2 or later). `ntfs-3g_ntfsprogs-2022.10.3.tgz` is the unmodified source of the ntfs-3g library and tools that Quillmount includes.

`Quillmount.dmg` SHA-256: `22b4ab7b8212cc1c13593a450d947fa956081a59c780c333b125b3d1089cf0f6`
