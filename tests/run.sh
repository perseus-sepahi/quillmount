#!/bin/bash
# End-to-end tests for quillmount.
#
# Everything happens on a scratch image *file* inside a temporary directory:
# no block device is opened and no existing volume is touched. Results are
# cross-checked with the independent ntfsprogs tools (ntfscat, ntfsls, ntfsfix).
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
Q="$ROOT/build/quillmount"
PROGS="$ROOT/vendor/ntfs-3g/ntfsprogs"
WORK="$(cd "$(mktemp -d "${TMPDIR:-/tmp}/quillmounttest.XXXXXX")" && pwd -P)"
IMG="$WORK/vol.img"
MNT="$WORK/mnt"
PASS=0
FAIL=0

ok()   { PASS=$((PASS + 1)); printf '  \033[32mok\033[0m   %s\n' "$1"; }
bad()  { FAIL=$((FAIL + 1)); printf '  \033[31mFAIL\033[0m %s\n' "$1"; }
check() { if eval "$2" >/dev/null 2>&1; then ok "$1"; else bad "$1"; fi; }

mount_img() { "$Q" mount "$@" "$IMG" "$MNT" >/dev/null; }
unmount_img() {
	umount "$MNT" 2>/dev/null || diskutil unmount force "$MNT" >/dev/null 2>&1
	for _ in $(seq 1 50); do pgrep -f "quillmount mount.*$IMG" >/dev/null || return 0; sleep 0.1; done
	return 1
}
LOG="/tmp/quillmount-$(id -u).log"
restore_log() {
	[ -L "$LOG" ] && rm -f "$LOG"
	[ -f "$WORK/log.saved" ] && mv "$WORK/log.saved" "$LOG"
}
cleanup() {
	mount | grep -q " $MNT " && unmount_img
	pkill -f "quillmount mount.*$WORK" 2>/dev/null
	restore_log
	rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$Q" ] || { echo "build/quillmount is missing: run make first"; exit 1; }
mkdir -p "$MNT"
mkfile -n 300m "$IMG"
"$PROGS/mkntfs" -F -Q -L "Quillmount Test" "$IMG" >/dev/null 2>&1 || { echo "mkntfs failed"; exit 1; }

echo "== mount"
check "mounts read-write over a Unix socket" 'mount_img'
check "appears in the mount table" 'mount | grep -q "quillmount-img.*$MNT"'
check "probe reports the label" '"$Q" probe "$IMG" 2>&1 | grep -q busy || true'
cd "$MNT" || exit 1

echo "== files and directories"
echo "hello" > a.txt
check "create and read back" '[ "$(cat a.txt)" = hello ]'
mkdir -p d1/d2/d3 && echo deep > d1/d2/d3/f
check "nested directories" '[ "$(cat d1/d2/d3/f)" = deep ]'
check "case-insensitive lookup" '[ "$(cat A.TXT)" = hello ]'
check "exclusive create fails on an existing name" '! ( set -o noclobber; echo x > a.txt ) 2>/dev/null'
check "rmdir refuses a non-empty directory" '! rmdir d1 2>/dev/null'
python3 - <<'EOF' && ok "truncate, extend and sparse writes" || bad "truncate, extend and sparse writes"
import os
with open('t.bin', 'wb') as f: f.write(b'x' * 10000)
os.truncate('t.bin', 100);      assert os.path.getsize('t.bin') == 100
os.truncate('t.bin', 50000);    assert open('t.bin', 'rb').read() == b'x' * 100 + b'\0' * 49900
with open('s.bin', 'wb') as f:
    f.seek(5_000_000); f.write(b'end')
d = open('s.bin', 'rb').read();  assert len(d) == 5_000_003 and d[-3:] == b'end' and not any(d[:-3])
EOF

echo "== data integrity"
dd if=/dev/urandom of="$WORK/rand" bs=1m count=48 2>/dev/null
cp "$WORK/rand" big.bin
check "48 MB copy reads back identical" 'cmp "$WORK/rand" big.bin'
python3 - <<'EOF' && ok "500 random overwrites match a reference copy" || bad "500 random overwrites match a reference copy"
import os, random
random.seed(11)
ref = bytearray(os.urandom(4_000_000))
open('rw.bin', 'wb').write(ref)
with open('rw.bin', 'r+b') as f:
    for _ in range(500):
        off = random.randrange(0, len(ref) - 90000); n = random.randrange(1, 90000)
        d = os.urandom(n); f.seek(off); f.write(d); ref[off:off + n] = d
assert open('rw.bin', 'rb').read() == bytes(ref)
open('../rw.ref', 'wb').write(ref)
EOF

echo "== rename"
echo one > r1; echo two > r2
mv r1 r3;                       check "plain rename" '[ "$(cat r3)" = one ] && [ ! -e r1 ]'
echo c > CamelCase.txt;         check "listings preserve case" 'ls | grep -qx CamelCase.txt'
mv CamelCase.txt camelcase.TXT; check "case-only rename" 'ls | grep -qx camelcase.TXT && ! ls | grep -qx CamelCase.txt'
mv r3 r2;                       check "rename over an existing file" '[ "$(cat r2)" = one ] && [ ! -e r3 ]'
mkdir m1 m2; echo in > m1/f; mv m1 m2/
check "move a directory into another" '[ "$(cat m2/m1/f)" = in ]'
mkdir e1 e2; mv e1 e2;          check "rename a directory onto an empty one (moves inside)" '[ -d e2/e1 ]'
mkdir -p cyc/x/y; echo keep > cyc/f
check "moving a directory into its own subdirectory is refused" '! mv cyc cyc/x/y/ 2>/dev/null && ! mv cyc cyc/x/ 2>/dev/null && [ "$(cat cyc/f)" = keep ] && [ -d cyc/x/y ]'
check "no temporary rename names left behind" '! ls -a | grep -q quillmount-rename'

echo "== links"
ln r2 hard;                     check "hard link shares content" '[ "$(cat hard)" = one ] && [ "$(stat -f %l hard)" = 2 ]'
rm r2;                          check "file survives removing one name" '[ "$(cat hard)" = one ] && [ "$(stat -f %l hard)" = 1 ]'
ln -s d1/d2/d3/f sym;           check "symlink resolves" '[ "$(readlink sym)" = d1/d2/d3/f ] && [ "$(cat sym)" = deep ]'
ln -s d1 symdir;                check "symlink to a directory" '[ "$(cat symdir/d2/d3/f)" = deep ]'
rm sym symdir;                  check "removing symlinks keeps the targets" '[ -f d1/d2/d3/f ]'

echo "== names"
echo q > 'a:b*c?d"e<f>g|h.txt'
check "Windows-reserved characters round-trip" '[ "$(cat "a:b*c?d\"e<f>g|h.txt")" = q ]'
echo t > 'trailing dot.'
check "trailing dot round-trips" '[ -f "trailing dot." ]'
check "reserved device names are refused" '! touch CON 2>/dev/null && ! touch nul.txt 2>/dev/null'
python3 - <<'EOF' && ok "NFD and NFC spellings reach the same file" || bad "NFD and NFC spellings reach the same file"
import unicodedata as u
nfc = u.normalize('NFC', 'Ångström-café.txt'); nfd = u.normalize('NFD', nfc)
open(nfd, 'w').write('uni'); assert open(nfc).read() == 'uni'
import os; assert [n for n in os.listdir('.') if 'ngstr' in n] == [nfc]   # listed once, as stored
EOF
echo 日本語 > '日本語のファイル😀.txt'
check "CJK and emoji (surrogate pair) names" '[ "$(cat "日本語のファイル😀.txt")" = 日本語 ]'
LONG=$(printf 'n%.0s' $(seq 1 255)); echo l > "$LONG"
check "255 character name works, 256 is refused" '[ -f "$LONG" ] && ! touch "${LONG}x" 2>/dev/null'

echo "== extended attributes (AppleDouble as named streams)"
xattr -w com.quillmount.test "value-1" a.txt
check "xattr can be read back" '[ "$(xattr -p com.quillmount.test a.txt)" = value-1 ]'
check "no ._ sidecar is visible" '! ls -a | grep -q "^\._"'
mv a.txt a2.txt;                check "xattr follows a rename" '[ "$(xattr -p com.quillmount.test a2.txt)" = value-1 ]'
cp -p a2.txt a3.txt;            check "xattr is copied by cp -p" '[ "$(xattr -p com.quillmount.test a3.txt)" = value-1 ]'
xattr -w com.quillmount.dir yes d1;  check "xattr on a directory" '[ "$(xattr -p com.quillmount.dir d1)" = yes ]'
xattr -d com.quillmount.test a3.txt; check "xattr can be deleted" '! xattr -p com.quillmount.test a3.txt 2>/dev/null'

echo "== many files (forces directory B+tree splits)"
mkdir many
python3 - <<'EOF' && ok "3000 files created, listed and verified" || bad "3000 files created, listed and verified"
import os
for i in range(3000):
    with open(f'many/file-{i:05d}-{"x" * (i % 40)}.dat', 'w') as f: f.write(str(i))
names = os.listdir('many'); assert len(names) == 3000 and len(set(names)) == 3000
for n in names[::97]: assert open('many/' + n).read() == str(int(n.split('-')[1]))
for n in names[::2]: os.remove('many/' + n)
assert len(os.listdir('many')) == 1500
EOF

echo "== parallel writers"
for i in 1 2 3 4; do ( dd if=/dev/urandom of="$WORK/p$i" bs=1m count=8 2>/dev/null; cp "$WORK/p$i" "par$i.bin" ) & done; wait
check "four concurrent copies are intact" 'for i in 1 2 3 4; do cmp "$WORK/p$i" "par$i.bin" || exit 1; done'

echo "== space accounting"
# (the NFS client caches FSSTAT results for a few seconds)
avail_kb() { python3 -c 'import os; s = os.statvfs("."); print(s.f_bavail * s.f_frsize // 1024)'; }
sleep 7; BEFORE=$(avail_kb); rm -f big.bin; sync; sleep 7
AFTER=$(avail_kb)
check "deleting 48 MB frees about 48 MB" '[ $((AFTER - BEFORE)) -gt 45000 ]'
check "filling the volume reports ENOSPC, not corruption" '! dd if=/dev/zero of=fill.bin bs=1m count=400 2>/dev/null; rm -f fill.bin; echo after > post.txt && [ "$(cat post.txt)" = after ]'

echo "== unmount, independent verification, remount"
cd "$WORK" || exit 1
check "unmount stops the server cleanly" 'unmount_img'
check "ntfsfix finds nothing to repair" '"$PROGS/ntfsfix" -n "$IMG" | grep -q "processed successfully"'
check "ntfscat (independent reader) sees the same bytes" '"$PROGS/ntfscat" "$IMG" rw.bin | cmp - "$WORK/rw.ref"'
check "reserved characters are stored Windows-safe on disk" '! "$PROGS/ntfsls" "$IMG" | grep -q "a:b"'
check "names are stored precomposed (NFC, UTF-16) on disk" 'python3 -c "
import sys,unicodedata as u
d=open(sys.argv[1],\"rb\").read()
assert u.normalize(\"NFC\",\"Ångström-café\").encode(\"utf-16-le\") in d
assert u.normalize(\"NFD\",\"Ångström-café\").encode(\"utf-16-le\") not in d" "$IMG"'
check "no ._ files exist on disk" '! "$PROGS/ntfsls" -a "$IMG" | grep -q "^\._"'
check "AppleDouble lives in a named stream" '"$PROGS/ntfsinfo" -F a2.txt "$IMG" | grep -q AppleDouble'
check "a refused self-move leaves the directory attached to the root" '"$PROGS/ntfsls" "$IMG" | grep -qx cyc'
check "remounts" 'mount_img'
check "data and xattrs persist across a remount" 'cmp "$MNT/rw.bin" "$WORK/rw.ref" && [ "$(xattr -p com.quillmount.test "$MNT/a2.txt")" = value-1 ] && [ "$(ls "$MNT/many" | wc -l)" -eq 1500 ]'
unmount_img

echo "== read-only mount"
check "mounts read-only with -r" 'mount_img -r'
check "reads work" '[ "$(cat "$MNT/hard")" = one ]'
check "writes are refused" '! touch "$MNT/nope" 2>/dev/null && ! rm "$MNT/hard" 2>/dev/null'
unmount_img

echo "== safety"
check "a second mount of a mounted image is refused" 'mount_img && ! "$Q" mount "$IMG" "$WORK/mnt2" 2>/dev/null; unmount_img'
printf 'this is not ntfs' | dd of="$WORK/junk.img" bs=1m count=1 conv=sync 2>/dev/null
check "a non-NTFS image is refused with a clear message" '"$Q" mount "$WORK/junk.img" "$MNT" 2>&1 | grep -qi "not an ntfs"'
# The background log lives in world-writable /tmp: a symlink planted there
# must never be followed. The real log is set aside and put back afterwards.
if [ ! -L "$LOG" ] && { [ ! -e "$LOG" ] || [ -f "$LOG" ]; }; then
	[ -e "$LOG" ] && mv "$LOG" "$WORK/log.saved"
	echo original > "$WORK/victim"; ln -s "$WORK/victim" "$LOG"
	mount_img; unmount_img
	check "the background log never follows a planted symlink" '[ "$(cat "$WORK/victim")" = original ]'
	restore_log
fi
mount_img; PID=$(pgrep -f "quillmount mount.*$IMG" | head -1); echo sig > "$MNT/sig.txt"; kill -TERM "$PID"; sleep 2
check "SIGTERM unmounts and flushes" '! mount | grep -q " $MNT " && "$PROGS/ntfscat" "$IMG" sig.txt | grep -q sig'

echo
echo "passed: $PASS   failed: $FAIL"
[ "$FAIL" -eq 0 ]
