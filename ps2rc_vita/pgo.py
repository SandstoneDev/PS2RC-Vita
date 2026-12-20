"""GCC profile-guided compilation (PGO) of the Vita build (PS2RC-Vita, own code).

A training build (--pgo generate) is instrumented; at the end of a run (hle_plat_exit, e.g. after --max-seconds) it
writes <data root>pgo.bin (tree/vita/hle/vita_pgo.c): "PGO1", then per unit u32 name length, the .gcda path as
compiled, u32 data length, the .gcda bytes. The use build (--pgo-use FILE [FILE ...]) splits each file back into
.gcda files next to the build's objects (obj/gen, obj/hle), merging several training runs with gcov-tool, and
compiles with the use flags. The profile is tied to the exact C of the training build: re-train after a change of
the translation, the pack or the HLE (functions that changed build without a profile, at the plain level).
The counts come from the player's own runs of his own game: like every build file, they stay on his PC."""
import os
import shutil
import struct
import subprocess

from . import toolchain as tcm

# training: the counter section for vita_pgo.c; VitaSDK's libgcov has no value / time profilers (empty stubs)
GENERATE = ["-fprofile-generate", "-fprofile-update=single", "-fprofile-info-section=gcov_info",
            "-fno-profile-values", "-fno-profile-reorder-functions"]
# use: counters of code that several threads share are not exact (-fprofile-correction); code the training never ran
# stays at the plain level (-fprofile-partial-training); units without a profile build plain (-Wno-missing-profile)
USE = ["-fprofile-use", "-fprofile-correction", "-fprofile-partial-training", "-fno-profile-values",
       "-fno-profile-reorder-functions", "-Wno-missing-profile"]
# training link: libgcov's __gcov_info_to_gcda for vita_pgo.c (its reference is weak, which pulls nothing from an archive)
LINK_GENERATE = ["-Wl,-u,__gcov_info_to_gcda", "-lgcov"]
SUBDIRS = ("gen", "hle")                     # the object folders of build.py: obj/gen (translation), obj/hle


class PgoError(Exception):
    pass


def split(pgo_bin, out_dir):
    """pgo.bin -> out_dir/<gen|hle>/<unit>.gcda; returns (units, bytes). The subfolder is the one the unit was
    compiled in (the last folder of its recorded path, either separator), so the build folder may move."""
    with open(pgo_bin, "rb") as f:
        b = f.read()
    if b[:4] != b"PGO1":
        raise PgoError("%s: not a PGO training dump (no PGO1 header)" % pgo_bin)
    o, units, total = 4, 0, 0
    while o < len(b):
        if o + 4 > len(b):
            raise PgoError("%s: truncated after %d units" % (pgo_bin, units))
        (ln,) = struct.unpack_from("<I", b, o)
        name = b[o + 4:o + 4 + ln].decode("utf-8", "replace")
        o += 4 + ln
        if o + 4 > len(b):
            raise PgoError("%s: truncated at %s" % (pgo_bin, name))
        (dl,) = struct.unpack_from("<I", b, o)
        data = b[o + 4:o + 4 + dl]
        o += 4 + dl
        if len(data) != dl:
            raise PgoError("%s: truncated at %s" % (pgo_bin, name))
        parts = name.replace("\\", "/").split("/")
        sub = parts[-2] if len(parts) >= 2 else ""
        if sub not in SUBDIRS or not parts[-1].endswith(".gcda"):
            continue                                  # not a unit of this build's layout
        os.makedirs(os.path.join(out_dir, sub), exist_ok=True)
        with open(os.path.join(out_dir, sub, parts[-1]), "wb") as f:
            f.write(data)
        units += 1
        total += dl
    return units, total


def install(pgo_bins, build_dir, sdk, log):
    """Replace the build's .gcda files with the profile of pgo_bins (one or more training dumps, merged)."""
    work = os.path.join(build_dir, "pgo")
    if os.path.isdir(work):
        shutil.rmtree(work)
    runs = []
    for i, p in enumerate(pgo_bins):
        d = os.path.join(work, "run%d" % i)
        n, nb = split(p, d)
        if not n:
            raise PgoError("%s: no units of this build (a dump of another build layout?)" % p)
        log("pgo: %s: %d units, %d bytes" % (p, n, nb))
        runs.append(d)
    prof = runs[0]
    if len(runs) > 1:                                 # gcov-tool merge, folder by folder, two at a time
        prof = os.path.join(work, "merged")
        tool = sdk.tool("arm-vita-eabi-gcov-tool")
        for sub in SUBDIRS:
            have = [os.path.join(r, sub) for r in runs if os.path.isdir(os.path.join(r, sub))]
            if not have:
                continue
            acc = os.path.join(work, "acc_" + sub)
            shutil.copytree(have[0], acc)
            for d in have[1:]:
                tmp = os.path.join(work, "tmp_" + sub)
                r = subprocess.run([tool, "merge", "-o", tmp, acc, d], stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, **tcm.hidden())
                if r.returncode:
                    raise PgoError("gcov-tool merge failed: %s" % r.stdout.decode("utf-8", "replace")[-400:])
                shutil.rmtree(acc)
                os.replace(tmp, acc)
            os.makedirs(prof, exist_ok=True)
            os.replace(acc, os.path.join(prof, sub))
    n = 0
    for sub in SUBDIRS:
        dst = os.path.join(build_dir, "obj", sub)
        os.makedirs(dst, exist_ok=True)
        for f in os.listdir(dst):                     # the previous profile's files: a unit without data builds plain
            if f.endswith(".gcda"):
                os.remove(os.path.join(dst, f))
        src = os.path.join(prof, sub)
        if os.path.isdir(src):
            for f in os.listdir(src):
                shutil.copyfile(os.path.join(src, f), os.path.join(dst, f))
                n += 1
    return n
