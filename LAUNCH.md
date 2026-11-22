# Quillmount launch record

## 1.0.0 (beta) — 22 November 2026

| | |
|---|---|
| Name | **Quillmount** (renamed from "Quill NTFS": NTFS is a registered Microsoft trademark, USPTO class 9) |
| Bundle ID | `com.williamsepahi.Quillmount` (helper `com.williamsepahi.Quillmount.helper`, daemon `com.williamsepahi.Quillmount.daemon`) |
| Price | Free, no paid tier. GPL-2.0-or-later (links libntfs-3g) |
| Platforms | macOS only, Apple silicon, minimum macOS 13 (tested on macOS 27) |
| Version / build | 1.0.0 / 1 |

### Name check (22 November 2026)
- `name_check.py` for "Quill NTFS", "Quill", "Quilldrive", "Quillwell", "Inkwell Drive", "Penwell", "Quillmount" (App Store US + CA, iPhone/iPad + Mac; GitHub).
  "Quillmount": no App Store or GitHub match. "Quill" alone is taken by 13+ App Store apps.
- Web search for "Quillmount": nothing found.
- Not done (owner): USPTO, CIPO and WIPO trademark searches for "Quillmount". Google Play not applicable.

### Where it is
- Website: https://perseus-sepahi.github.io/software/quillmount/ (status beta), with
  [privacy](https://perseus-sepahi.github.io/software/quillmount/privacy/) and
  [support](https://perseus-sepahi.github.io/software/quillmount/support/) pages.
- GitHub (public): https://github.com/perseus-sepahi/quillmount
- Release: https://github.com/perseus-sepahi/quillmount/releases/tag/v1.0.0
  - `Quillmount.dmg`: Developer ID signed (hardened runtime), app and DMG both notarized (Accepted) and stapled.
    SHA-256 `b7ef28e6e65b277082824bd32a01b4564511995b77d66182cebf6a512e45b986`. The public download was re-fetched and matched.
  - `ntfs-3g_ntfsprogs-2022.10.3.tgz`: unmodified upstream source (GPL corresponding source).

### App Store
Not submitted, and it can't be in this form: Mac App Store guideline 2.4.5 requires the App Sandbox and
forbids escalating to root or installing helpers. Quillmount opens raw disks as root, runs `mount_nfs`
and installs a launchd daemon. An App Store edition would need a rebuild on Apple's FSKit (other NTFS
drivers ship on the Mac App Store that way). That would be the same app and name, added as
`macOS/AppStore/`, and is future work.

### Stripe, discount codes
None (free app).

### Tests at release
- `make test`: 54/54 end-to-end checks on a scratch image.
- The notarized helper from inside the DMG mounted a fresh NTFS image, wrote a file, and `ntfscat` read it back.
- Not tested: a physical disk mounted with administrator rights, and the launchd helper install. Both need the owner's password.

### Owner's remaining steps
1. Try it on a real drive you have a backup of: install from the DMG, then **Mount ▸ Read-only**, then **Read & write**.
   Quit Paragon NTFS (or turn off its automatic mounting) first, so the two drivers don't compete.
2. Optional trademark searches for "Quillmount" (USPTO, CIPO, WIPO).
3. When it has held up on real drives, change the website status from `beta` to `released`.

### Rebuilding a release
`make release` → `macOS/Direct/Quillmount.dmg` (uses the `notary` keychain profile), then
`gh release create v<version> --repo perseus-sepahi/quillmount --notes-file macOS/Direct/release-notes.md macOS/Direct/Quillmount.dmg build/ntfs-3g_ntfsprogs-2022.10.3.tgz`.
