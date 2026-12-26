# SPDX-License-Identifier: GPL-2.0-only
# list.py <directory> [plain]: all files below it with what stat, readlink and listxattr
# say and an MD5 of the contents, for a comparison.
# "plain" leaves out the attributes, and has the MD5 of the whole contents.
import hashlib, os, stat, sys
top, plain = sys.argv[1], len(sys.argv) > 2
def line(path):
    st = os.lstat(path)
    kind = {stat.S_IFREG: "f", stat.S_IFDIR: "d", stat.S_IFLNK: "l", stat.S_IFCHR: "c",
            stat.S_IFBLK: "b", stat.S_IFIFO: "p", stat.S_IFSOCK: "s"}[stat.S_IFMT(st.st_mode)]
    extra = md5 = ""
    if kind == "f":
        # Blocks of zeros count like holes, and are not read if they are some
        h = hashlib.md5()
        with open(path, "rb") as f:
            pos = 0
            while pos < st.st_size:
                try:
                    if not plain:
                        pos = os.lseek(f.fileno(), pos, os.SEEK_DATA) >> 13 << 13
                except OSError:
                    break
                b = os.pread(f.fileno(), 8192, pos)
                if not b:
                    break
                if plain:
                    h.update(b)
                elif b.strip(b"\0"):
                    h.update(b"%d " % pos + b)
                pos += 8192
        md5 = h.hexdigest()
    elif kind == "l":
        extra = os.readlink(path)
    elif kind in "cb":
        extra = "%d:%d" % (os.major(st.st_rdev), os.minor(st.st_rdev))
    names = [] if plain else sorted(os.listxattr(path, follow_symlinks=False))
    attrs = ",".join("%s=%s" % (n, os.getxattr(path, n, follow_symlinks=False).hex()) for n in names)
    return "|".join([path[len(top):] or "/", kind, "%04o" % stat.S_IMODE(st.st_mode),
                     str(st.st_uid), str(st.st_gid), str(st.st_size), str(st.st_nlink),
                     "%d.%09d" % (st.st_mtime_ns // 10**9, st.st_mtime_ns % 10**9),
                     extra, md5] + ([] if plain else [attrs]))
out = [line(top)]
for d, dirs, files in os.walk(top, onerror=lambda e: print("ERROR", e)):
    for name in dirs + files:
        try:
            out.append(line(os.path.join(d, name)))
        except OSError as e:
            out.append("ERROR %s" % e)
sys.stdout.buffer.write("".join(l + "\n" for l in sorted(out)).encode(errors="surrogateescape"))
