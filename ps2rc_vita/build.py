"""The Vita build of one translation, in Python (no bash, no make, no WSL):

  prepare_gen   step 1 of mk/build.sh: hooks of the pack profile, trap set, text patch, MFC0,
                the Vita profile's zones / natives, sites; layout_apply with the Vita cold list; + the vcd glue and the
                generated VU0 micro code include
  hle_set       steps 2-3 of mk/build.sh (target host's module subdirs, as the device build was made from) + the Vita
                layer: platform, device layer, services, audio, final Vita copies, the inputs of a developer
                profile, bind --fidst, runtime headers
  compile       generated units and HLE units (the profile's flags) in one memory-capped pool; with --pgo generate /
                --pgo-use the GCC profile flags of pgo.py on both
  link          p22y link line + section ordering + velf_pad check / relink
  self          vita-elf-create -e module_config.yml, vita-make-fself -c -s
"""
import glob
import hashlib
import json
import os
import shlex
import shutil
import subprocess
import sys

from . import SRC, VITA
from . import pgo as pgomod
from . import toolchain as tcm
from . import velfpad

GEN_SKIP = ()          # every .c of gen/ is a unit


class BuildError(Exception):
    def __init__(self, code, message, log=None, tail=None):
        super().__init__(message)
        self.code, self.message, self.log, self.tail = code, message, log, tail or []


def assign(text):
    """KEY=value lines of ps2rc.pack shell / profile -> dict"""
    d = {}
    for ln in text.splitlines():
        if "=" not in ln:
            continue
        k, v = ln.split("=", 1)
        sp = shlex.split(v, posix=True)
        d[k] = " ".join(sp) if sp else ""
    return d


def words(s):
    return shlex.split(s, posix=False) if s else []


def sha(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


class VitaBuild:
    def __init__(self, bdir, pack_name, vprof, lists_dir, sdk, progress, env, logdir, private=None, jobs=8):
        self.b = bdir
        self.pack_name = pack_name
        self.vp = vprof                       # the [profile.<name>] table of the Vita pack file
        self.lists = lists_dir
        self.sdk = sdk
        self.p = progress
        self.env = env
        self.logdir = logdir
        self.private = private
        self.jobs = jobs

    # --- helpers ---------------------------------------------------------------------------------------------
    def x(self, s):
        return s.replace("{lists}", self.lists) if isinstance(s, str) else s

    def py(self, script, *args, log="prepare.log"):
        cmd = [sys.executable, os.path.join(SRC, script)] + [str(a) for a in args]
        lg = os.path.join(self.logdir, log)
        with open(lg, "a", encoding="utf-8") as f:
            f.write("\n$ %s\n" % " ".join(cmd))
        r = subprocess.run(cmd, cwd=SRC, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           stdin=subprocess.DEVNULL, **tcm.hidden())
        out = r.stdout.decode("utf-8", "replace")
        with open(lg, "a", encoding="utf-8") as f:
            f.write(out)
        for ln in out.splitlines()[-6:]:
            self.p.log("  " + ln)
        if r.returncode:
            raise BuildError("prepare", "%s ended with code %d" % (os.path.basename(script), r.returncode), lg,
                             out.splitlines()[-25:])
        return out

    def pack_vars(self, gen_dir):
        from ps2rc import pack as packmod
        pk = packmod.load(self.pack_name)
        sh = assign(packmod.shell(pk))
        prof = assign(packmod.profile(pk, self.vprof_base, self.b, gen_dir))
        return pk, sh, prof

    vprof_base = "public"
    pgo = None                                            # None, ("generate",) or ("use", [pgo.bin, ...])

    # --- 1. generated units ------------------------------------------------------------------------------------
    def prepare_gen(self, trans, modules_dir, vu0d_inc):
        b = self.b
        for d in ("gen", "gen_prep"):
            if os.path.isdir(os.path.join(b, d)):
                shutil.rmtree(os.path.join(b, d))
        os.makedirs(os.path.join(b, "gen_prep"))
        os.makedirs(os.path.join(b, "gen"))
        _pk, sh, prof = self.pack_vars(modules_dir)
        self.sh, self.prof = sh, prof
        hooks = prof["PROF_HOOKS"]
        zones = self.x(self.vp.get("zones")) or prof.get("PROF_ZONES") or sh.get("PACK_ZONES")
        natives = self.x(self.vp.get("natives") or "")
        args = [trans, hooks, os.path.join(b, "gen_prep")]
        if sh.get("PACK_PATCH_DIR"):
            args.append(sh["PACK_PATCH_DIR"])
        if sh.get("PACK_TRAPSET"):
            args += ["--trapset", sh["PACK_TRAPSET"]]
        if sh.get("PACK_TEXTPATCH"):
            args += ["--textpatch", sh["PACK_TEXTPATCH"]]
        args.append("--fix-mfc0")
        for cf in words(sh.get("PACK_CALLFLUSH", "")):
            args += ["--callflush", cf]
        args += ["--zones", zones]
        if natives:
            args += ["--native", natives]
        if sh.get("PACK_SITES"):
            args += ["--sites", sh["PACK_SITES"]]
        self.py(os.path.join("ps2rc", "pipeline", "prepare_gen.py"), *args)
        la = [os.path.join(b, "gen_prep"), os.path.join(b, "gen")]
        if self.vp.get("cold"):
            la += ["--cold", self.x(self.vp["cold"])]
        self.py(os.path.join("ps2rc", "pipeline", "layout_apply.py"), *la)
        # lever vcd: the glue (own code) + the micro code include generated from the player's disc
        shutil.copyfile(os.path.join(VITA, "glue", "vu0d_gen.c"), os.path.join(b, "gen", "vu0d_gen.c"))
        shutil.copyfile(vu0d_inc, os.path.join(b, "gen", "vu0d_micro.inc"))
        # runtime header of the generated units
        os.makedirs(os.path.join(b, "rt"), exist_ok=True)
        self.py(os.path.join("ps2rc", "pipeline", "patch_rt_header.py"), os.path.join(SRC, "runtime", "r5900_rt.h"),
                os.path.join(b, "rt", "r5900_rt.h"), "--mode", "psp", "--alias", "call", "--maskbase",
                "--y", self.vp["gen_y"])

    # --- 2. HLE source set ---------------------------------------------------------------------------------------
    def _copy_dir(self, d, dst, target="host"):
        for sub in (d, os.path.join(d, target)):
            if not os.path.isdir(sub):
                continue
            for f in sorted(os.listdir(sub)):
                if f.endswith((".c", ".h", ".S")) and os.path.isfile(os.path.join(sub, f)):
                    shutil.copyfile(os.path.join(sub, f), os.path.join(dst, f))

    def _add(self, x, dst):
        if os.path.isdir(x):
            self._copy_dir(x, dst)
        else:
            shutil.copyfile(x, os.path.join(dst, os.path.basename(x)))

    def hle_set(self, audio=True):
        b = self.b
        hle, rt = os.path.join(b, "hle"), os.path.join(b, "hle", "rt")
        if os.path.isdir(hle):
            shutil.rmtree(hle)
        os.makedirs(rt)
        sh, prof = self.sh, self.prof
        # mk/build.sh step 2 (target host: the device build was assembled from the host build's HLE folder)
        self._copy_dir(os.path.join(SRC, "hle", "core"), hle)
        for d in words(sh.get("PACK_SOURCES", "")):
            self._copy_dir(d, hle)
        shutil.copyfile(os.path.join(SRC, "runtime", "r5900_rt.c"), os.path.join(hle, "r5900_rt.c"))
        shutil.copyfile(prof["PROF_HOOKS"], os.path.join(hle, "hooks.def"))
        if audio and sh.get("PACK_AUDIO_SOURCES"):
            self._copy_dir(os.path.join(SRC, "audio"), hle)
            for d in words(sh["PACK_AUDIO_SOURCES"]):
                self._copy_dir(d, hle)
        for f in words(prof.get("PROF_EXCLUDE", "")):
            p = os.path.join(hle, f)
            if os.path.exists(p):
                os.remove(p)
        for x in words(prof.get("PROF_EXTRA", "")):
            self._add(x, hle)
        for x in words(prof.get("PROF_INCLUDE", "")):
            self._add(x, rt)
        if audio:
            for x in words(prof.get("PROF_AUDIO_EXTRA", "")):
                self._add(x, hle)
            for x in words(prof.get("PROF_AUDIO_INCLUDE", "")):
                self._add(x, rt)
        for g in words(prof.get("PROF_GEN", "")):
            gpath, gdef, ginc, gaud = g.rsplit(":", 3)
            if gaud == "1" and not audio:
                continue
            shutil.copyfile(gpath, os.path.join(rt if ginc == "1" else hle, os.path.basename(gpath)))
        # the Vita layer: no host platform, the device layer, the final Vita copies of core / pack files
        for f in ("hle_host.c", "rmb_check.c", "hle_mcfs_host.c", "hle_w3d_host.c"):
            p = os.path.join(hle, f)
            if os.path.exists(p):
                os.remove(p)
        os.replace(os.path.join(hle, "hle_raster.c"), os.path.join(rt, "hle_raster.c"))   # #included by the Vita one
        for f in sorted(os.listdir(os.path.join(VITA, "hle"))):
            if os.path.isfile(os.path.join(VITA, "hle", f)):     # files only: shaders/ holds the Cg sources of the
                shutil.copyfile(os.path.join(VITA, "hle", f), os.path.join(hle, f))   # embedded shader text
        var = self.vp.get("vita_variant")                 # gxp: device layer with compiled shader arrays (dev);
        if var:                                           # rtsh: shaders compiled on the player's Vita (release)
            vd = os.path.join(VITA, "var_" + var)
            if not os.path.isdir(vd):
                raise BuildError("tree", "the tree has no Vita layer variant %s" % var)
            for f in sorted(os.listdir(vd)):
                if f == "REMOVE.txt":                     # common files this layer does not have
                    for r in open(os.path.join(vd, f), encoding="ascii").read().split():
                        if os.path.exists(os.path.join(hle, r)):
                            os.remove(os.path.join(hle, r))   # (a copy in the build folder, made above)
                    continue
                shutil.copyfile(os.path.join(vd, f), os.path.join(hle, f))
        if self.vp.get("private_hle"):
            if not self.private:
                raise BuildError("private", "profile needs --private-inputs (%s)" % ", ".join(self.vp["private_hle"]))
            for f in self.vp["private_hle"]:
                shutil.copyfile(os.path.join(self.private, f), os.path.join(hle, f))
        inc = os.path.join(b, "inc")
        os.makedirs(inc, exist_ok=True)
        for f in os.listdir(os.path.join(VITA, "inc")):
            shutil.copyfile(os.path.join(VITA, "inc", f), os.path.join(inc, f))
        shutil.copyfile(os.path.join(VITA, "module_config.yml"), os.path.join(b, "module_config.yml"))
        # hook bindings, the pack's values, the runtime header of the HLE units
        self.py(os.path.join("ps2rc", "bind.py"), prof["PROF_HOOKS"], os.path.join(hle, "hle_bind.h"), hle)
        if self.vp.get("fidst_bind"):
            self.py(os.path.join("ps2rc", "bind.py"), "--fidst", prof["PROF_HOOKS"], os.path.join(hle, "hle_bind.h"),
                    hle)
        self.py(os.path.join("ps2rc", "pack.py"), "cheader", self.pack_name, os.path.join(hle, "hle_pack.h"))
        self.py(os.path.join("ps2rc", "pipeline", "patch_rt_header.py"), os.path.join(SRC, "runtime", "r5900_rt.h"),
                os.path.join(rt, "r5900_rt.h"), "--mode", "psp", "--alias", "call", "--maskbase",
                "--y", self.vp["hle_y"])

    # --- 3. compile --------------------------------------------------------------------------------------------
    def compile(self):
        b, gcc = self.b, self.sdk.gcc
        og, oh = os.path.join(b, "obj", "gen"), os.path.join(b, "obj", "hle")
        lg = os.path.join(self.logdir, "cc")
        for d in (og, oh, lg):
            os.makedirs(d, exist_ok=True)
        gflags = list(self.vp["gen_cflags"])
        hflags = list(self.vp["hle_cflags"]) + ["-D" + d for d in self.vp["hle_defines"]]
        if getattr(self, "debug_prefix_map", None):        # developer: DWARF paths as another build dir's
            hflags.append("-fdebug-prefix-map=%s=%s" % (os.path.abspath(b), self.debug_prefix_map))
        if self.pgo:                                        # GCC PGO: both the generated and the HLE units
            if self.pgo[0] == "use":
                try:
                    n = pgomod.install(self.pgo[1], b, self.sdk, self.p.log)
                except pgomod.PgoError as e:
                    raise BuildError("pgo", str(e))
                self.p.log("pgo: %d .gcda files installed (use build)" % n)
            extra = pgomod.GENERATE if self.pgo[0] == "generate" else pgomod.USE
            gflags += extra
            hflags += extra
        stamp_path = os.path.join(b, "obj", "stamps.json")
        stamps = json.load(open(stamp_path)) if os.path.exists(stamp_path) else {}
        jobs, keys = [], {}
        gen = os.path.join(b, "gen")
        for src in sorted(glob.glob(os.path.join(gen, "*.c"))):
            n = os.path.splitext(os.path.basename(src))[0]
            argv = [gcc] + gflags + ["-I" + os.path.join(b, "rt"), "-I" + gen, "-c", src, "-o",
                                     os.path.join(og, n + ".o")]
            jobs.append(("gen/" + n, argv, b, os.path.join(lg, "gen_" + n + ".txt"), os.path.getsize(src)))
        for src in sorted(glob.glob(os.path.join(b, "hle", "*.c"))):
            n = os.path.splitext(os.path.basename(src))[0]
            argv = [gcc] + hflags + ["-include", "inc/vita_compat.h", "-Iinc", "-Ihle/rt", "-Ihle", "-I" + gen,
                                     "-c", "hle/%s.c" % n, "-o", "obj/hle/%s.o" % n]
            jobs.append(("hle/" + n, argv, b, os.path.join(lg, "hle_" + n + ".txt"), os.path.getsize(src)))
        asm = os.path.join(b, "hle", "vita_ucontext.S")
        if os.path.exists(asm):
            jobs.append(("hle/vita_ucontext_asm", [gcc] + list(self.arch) + ["-c", "hle/vita_ucontext.S", "-o",
                                                                               "obj/hle/vita_ucontext_asm.o"],
                         b, os.path.join(lg, "hle_vita_ucontext_asm.txt"), 0))
        # per-object stamp: command line + source + headers of its folders (a change of any header rebuilds the folder)
        hdr = {"gen": self._dir_hash([os.path.join(b, "rt"), gen], (".h", ".inc")),
               "hle": self._dir_hash([os.path.join(b, "hle"), os.path.join(b, "hle", "rt"), os.path.join(b, "inc")],
                                     (".h", ".c", ".inc"))}
        todo = []
        for k, argv, cwd, log, size in jobs:
            src = argv[argv.index("-c") + 1]
            out = os.path.join(cwd, argv[argv.index("-o") + 1])
            gcda = os.path.splitext(out)[0] + ".gcda"         # a use build: the unit's profile is an input too
            prof = sha(gcda) if self.pgo and self.pgo[0] == "use" and os.path.exists(gcda) else None
            parts = [argv, sha(os.path.join(cwd, src)), hdr[k.split("/")[0]]] + ([prof] if prof else [])
            key = hashlib.sha256(json.dumps(parts).encode()).hexdigest()
            keys[k] = key
            if stamps.get(k) == key and os.path.exists(out):
                continue
            if os.path.exists(log):
                os.remove(log)
            todo.append((size, k, argv, cwd, log))
        todo.sort(key=lambda t: -t[0])                   # biggest first
        nj = tcm.jobs_for(self.jobs)
        self.p.log("compile: %d of %d units (%d kept), %d jobs" % (len(todo), len(jobs), len(jobs) - len(todo), nj))
        res = tcm.run_pool([(k, a, c, l) for _s, k, a, c, l in todo], nj, self.p)
        bad = sorted(k for k, rc in res.items() if rc)
        for k in res:
            if not res[k]:
                stamps[k] = keys[k]
        with open(stamp_path, "w") as f:
            json.dump(stamps, f, indent=0, sort_keys=True)
        if bad:
            log = os.path.join(lg, bad[0].replace("/", "_") + ".txt")
            raise BuildError("compile", "%d units failed, first %s" % (len(bad), bad[0]), log,
                             open(log, encoding="utf-8", errors="replace").read().splitlines()[-25:])
        return len(todo), len(jobs)

    def _dir_hash(self, dirs, exts):
        h = hashlib.sha256()
        for d in dirs:
            for f in sorted(os.listdir(d)):
                p = os.path.join(d, f)
                if f.endswith(exts) and os.path.isfile(p):
                    h.update(f.encode() + b"\0" + sha(p).encode())
        return h.hexdigest()

    @property
    def arch(self):
        return self.link_cfg["arch"]

    # --- 4. link + velf_pad ------------------------------------------------------------------------------------
    def link(self):
        b = self.b
        ld = os.path.join(b, "link")
        os.makedirs(ld, exist_ok=True)
        for f in ("ps2rc_vita.elf", "ps2rc_vita.map"):
            if os.path.exists(os.path.join(ld, f)):
                os.remove(os.path.join(ld, f))
        order = self.x(self.vp.get("order") or "")
        lx = []
        if order:
            shutil.copyfile(order, os.path.join(ld, "order.ld"))
            lx = ["-Wl,--section-ordering-file=order.ld"]
        # exactly the objects of the current sources (objects of sources a profile no longer has stay unused)
        gen_o = [os.path.join(b, "obj", "gen", os.path.splitext(os.path.basename(c))[0] + ".o")
                 for c in glob.glob(os.path.join(b, "gen", "*.c"))]
        hle_o = [os.path.join(b, "obj", "hle", os.path.splitext(os.path.basename(c))[0] + ".o")
                 for c in glob.glob(os.path.join(b, "hle", "*.c"))]
        if os.path.exists(os.path.join(b, "hle", "vita_ucontext.S")):
            hle_o.append(os.path.join(b, "obj", "hle", "vita_ucontext_asm.o"))
        objs = sorted(gen_o) + sorted(hle_o)
        miss = [o for o in objs if not os.path.exists(o)]
        if miss:
            raise BuildError("link", "objects missing: %s" % ", ".join(os.path.basename(m) for m in miss[:5]))
        log = os.path.join(self.logdir, "link.txt")

        def run(extra):
            argv = [self.sdk.gcc] + self.arch + ["-Wl,-q", "-Wl,-Map,ps2rc_vita.map"] + lx + \
                ["-o", "ps2rc_vita.elf"] + objs + extra + list(self.vp.get("libs_pre", [])) + self.link_cfg["libs"] + \
                (pgomod.LINK_GENERATE if self.pgo and self.pgo[0] == "generate" else [])
            if os.path.exists(log):
                os.remove(log)
            return tcm.run(argv, ld, log)

        rc = run([])
        if rc:
            raise BuildError("link", "link failed (code %d)" % rc, log,
                             open(log, encoding="utf-8", errors="replace").read().splitlines()[-25:])
        elf = os.path.join(ld, "ps2rc_vita.elf")
        st = velfpad.check(elf)
        self.p.log("velf_pad: %s" % st.text)
        if st.pad:
            padc = os.path.join(ld, "velf_pad.c")
            velfpad.write_pad(padc, st.pad)
            pado = os.path.join(ld, "velf_pad.o")
            rc = tcm.run([self.sdk.gcc, "-O2", "-mcpu=cortex-a9", "-mthumb", "-mfloat-abi=hard", "-c", padc, "-o",
                          pado], ld, os.path.join(self.logdir, "velf_pad.txt"))
            if rc or run([pado]):
                raise BuildError("link", "relink with the velf pad failed", log)
            st = velfpad.check(elf)
            self.p.log("velf_pad after relink: %s" % st.text)
            if st.pad:
                raise BuildError("link", "text segment still too close to the RW segment (%s)" % st.text)
        return elf

    # --- 5. SELF -------------------------------------------------------------------------------------------------
    def make_self(self):
        ld = os.path.join(self.b, "link")
        shutil.copyfile(os.path.join(self.b, "module_config.yml"), os.path.join(ld, "module_config.yml"))
        for f in ("ps2rc_vita.velf", "eboot.bin"):
            if os.path.exists(os.path.join(ld, f)):
                os.remove(os.path.join(ld, f))
        if tcm.run([self.sdk.tool("vita-elf-create"), "-e", "module_config.yml", "ps2rc_vita.elf", "ps2rc_vita.velf"],
                   ld, os.path.join(self.logdir, "velf.txt")):
            raise BuildError("self", "vita-elf-create failed", os.path.join(self.logdir, "velf.txt"))
        if tcm.run([self.sdk.tool("vita-make-fself"), "-c", "-s", "ps2rc_vita.velf", "eboot.bin"], ld,
                   os.path.join(self.logdir, "fself.txt")):
            raise BuildError("self", "vita-make-fself failed", os.path.join(self.logdir, "fself.txt"))
        return os.path.join(ld, "eboot.bin")
