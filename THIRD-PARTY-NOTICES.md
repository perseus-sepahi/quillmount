# Third-party notices

Quillmount is distributed under the GNU General Public License, version 2 or
later (see `LICENSE`). It includes the following software.

## ntfs-3g 2022.10.3

Source: https://github.com/tuxera/ntfs-3g (release tarball
`ntfs-3g_ntfsprogs-2022.10.3.tgz`, SHA-256
`f20e36ee68074b845e3629e6bced4706ad053804cbaf062fbae60738f854170c`).
`scripts/build-vendor.sh` downloads and verifies exactly this file; a copy is
also attached to every Quillmount release on GitHub, so the complete
corresponding source is available from the same place as the binaries.

- **libntfs-3g** (linked into `quillmount`): GNU Library General Public License,
  version 2 or later.
- **ntfsprogs** (`mkntfs`, `ntfsfix`, `ntfsinfo`, `ntfslabel`, shipped in
  `Quillmount.app/Contents/Helpers`): GNU General Public License, version 2 or
  later.

Copyright (c) 2000-2022 the Linux-NTFS project, Tuxera Inc. and the ntfs-3g
contributors (see `AUTHORS` and `CREDITS` in the ntfs-3g source).

Quillmount itself does not modify the ntfs-3g sources.

## Trademarks

NTFS and Windows are trademarks of Microsoft Corporation. Quillmount is not
affiliated with or endorsed by Microsoft.
