"""One Vita conversion: disc -> identify -> extract -> analysis -> translate (Vita profile levers) -> extras -> modules
(+ VU0 micro code for lever vcd) -> prepare -> compile -> link (+ velf_pad) -> self -> vpk -> stage -> verify.

identify / extract / analysis / extras / modules are the PS2RC converter core (ps2rc.convert.pipeline.Conversion of the
frozen tree), reused as they are; the rest is Vita. Every step keeps a record (inputs' fingerprint) and is skipped
when nothing changed (compile: per object)."""
import hashlib
import json
import os
import shutil
import sys
import time

from . import PACKS, SRC, VENDOR, VERSION, VITA, bootstrap

bootstrap()

from ps2rc.convert import pipeline as base                     # noqa: E402  (the frozen PS2RC converter core)
from ps2rc.convert.identify import IdentifyError, identify     # noqa: E402
from ps2rc.convert.recipe import Recipe                        # noqa: E402
from ps2rc.convert.stage import Md5Cache, Stager, manifest     # noqa: E402
from ps2rc.convert.steps import ConvertError, fingerprint, run_logged, sha_file, tree_hash   # noqa: E402

from . import build as vbuild      # noqa: E402
from . import package              # noqa: E402
from . import settings as vsettings  # noqa: E402
from . import toolchain as tcm     # noqa: E402

try:
    import tomllib
except ImportError:                 # pragma: no cover
    tomllib = None

STEPS = [("identify", "Identify the disc"), ("extract", "Read the boot program, overlays, disc map"),
         ("analysis", "Analyse the program (functions)"), ("extras", "Overlay constructors, trap set"),
         ("translate", "Translate the program to C"), ("modules", "Game modules from generators"),
         ("prepare", "Prepare the C units and the runtime sources"), ("compile", "Compile (arm-vita-eabi-gcc)"),
         ("link", "Link"), ("self", "Make eboot.bin (SELF)"), ("vpk", "Package the VPK with your LiveArea"),
         ("stage", "Copy the game data into the data folder"), ("verify", "Verify the output")]

README = """PS2RC-Vita - your own converted copy. Do not share these files.

This folder was made on your PC from YOUR OWN game disc by the PS2RC-Vita converter %s. The package (.vpk) and the
data folder contain code and files derived from your disc: they are for your own use on your own PS Vita and must not
be uploaded, shared or sold.

Install (a PS Vita that runs homebrew is needed):
  1. copy data/PS2RCC001/ to ux0:data/PS2RCC001/ on the Vita (VitaShell: FTP or USB);
  2. copy %s to the Vita and install it with VitaShell;
  3. start "%s" from the LiveArea.

Saves: ux0:data/PS2RCC001-saves/ (made by the game at the first save). Do not delete that folder. The data folder
ux0:data/PS2RCC001/ holds no saves: it can be copied again or replaced (e.g. by a newer conversion).
"""


def load_vita_pack(name):
    p = os.path.join(PACKS, name + ".toml")
    if not os.path.exists(p):
        return None
    with open(p, "rb") as f:
        d = tomllib.load(f)
    pp = os.path.join(PACKS, name + ".private.toml")       # developer profiles (never published), merged over
    if os.path.exists(pp):
        with open(pp, "rb") as f:
            priv = tomllib.load(f)
        for k, v in priv.items():
            if isinstance(v, dict):
                d.setdefault(k, {}).update(v)
            else:
                d[k] = v
    dev_cfg = os.path.join(PACKS, name + ".dev.cfg")
    if os.path.exists(dev_cfg):
        with open(dev_cfg, "rb") as f:
            d.setdefault("cfg", {})["dev_bytes"] = f.read()
    return d


class Options(base.Options):
    def __init__(self, source, out, **kw):
        super().__init__(source, out, **kw)
        self.vprofile = kw.get("vprofile", "vita-release")
        self.vitasdk = kw.get("vitasdk")
        self.private = kw.get("private")
        self.livearea = dict(kw.get("livearea") or {})       # {slot: png path}
        self.disc_art = bool(kw.get("disc_art"))             # empty slots: the pack's pictures of the player's disc
        self.folder = kw.get("folder")
        self.profile = "public"                                # the pack's build profile the Vita one builds on
        self.stage_disc = kw.get("stage_disc", True)
        self.debug_prefix_map = kw.get("debug_prefix_map")    # developer: reproduce another build's DWARF paths
        self.pgo_generate = bool(kw.get("pgo_generate"))       # GCC PGO: training build / counts of training runs
        self.pgo_use = list(kw.get("pgo_use") or [])


class VitaConversion(base.Conversion):
    def __init__(self, opts, progress=None):
        super().__init__(opts, progress)
        self.repo = SRC

    # step bar
    def _idx(self, name):
        return [n for n, _t in STEPS].index(name) + 1

    def _step_begin(self, name):
        self.p.check_cancel()
        self.p.emit("step", self._idx(name), len(STEPS), name, dict(STEPS)[name])

    def _setup_env(self, pack_name):
        if not self.o.work:
            self.o.work = os.path.join(os.path.abspath(self.o.out), "_ps2rc_vita_work")
        super()._setup_env(pack_name)
        self.env["PYTHONPATH"] = os.pathsep.join([SRC, VENDOR])
        self.env["PYTHONNOUSERSITE"] = "1"
        self.env["PYTHONDONTWRITEBYTECODE"] = "1"

    def _run(self):
        o, p = self.o, self.p
        t_all = time.time()
        dev_analysis = None
        self._step_begin("identify")
        t0 = time.time()
        self.disc = self._open_disc(o.layout, dev_analysis)
        try:
            ident = identify(self.disc, self.repo, o.pack)
        except IdentifyError as e:
            raise ConvertError(e.code, e.message, e.hint)
        self.ident, self.pack = ident, ident.pack
        self.vpack = load_vita_pack(self.pack.name)
        if self.vpack is None:
            raise ConvertError("pack", "game pack %s has no PS Vita recipe" % self.pack.name,
                               "this game is not supported on the Vita by this converter version")
        if o.vprofile not in self.vpack.get("profile", {}):
            raise ConvertError("options", "no Vita profile %r (have: %s)" % (o.vprofile,
                                                                           ", ".join(self.vpack["profile"])))
        self.vp = self.vpack["profile"][o.vprofile]
        if o.pgo_generate and o.pgo_use:
            raise ConvertError("options", "--pgo-generate and --pgo-use exclude each other")
        for f in o.pgo_use:
            if not os.path.isfile(f):
                raise ConvertError("options", "--pgo-use: no file %s" % f)
        if self.vp.get("private") and not o.private:
            raise ConvertError("options", "Vita profile %s needs --private-inputs (developer inputs that are never "
                               "shipped)" % o.vprofile)
        os.makedirs(o.out, exist_ok=True)
        self._setup_env(self.pack.name)
        p.open_log(self.log)
        self.recipe = Recipe(self.pack, dev_analysis)
        self.translation = os.path.join(self.work, "translation_vita")
        serial = "".join(c for c in ident.serial if c.isalnum())
        self.folder_dir = os.path.abspath(o.folder) if o.folder else \
            os.path.join(os.path.abspath(o.out), "PS2RC-Vita_" + serial)
        self.vpk_name = "PS2RC-Vita_%s.vpk" % serial
        app = self.vpack["app"]
        self.data_root = self.vp.get("data_root") or app["data_root"]
        self.data_dir = os.path.join(self.folder_dir, *self.data_root.split(":", 1)[1].strip("/").split("/"))
        p.info("PS2RC-Vita converter %s; disc: %s (%s), %s version %s, %s; boot program %s, SHA-256 %s"
               % (VERSION, self.disc.label, self.disc.kind, ident.serial, ident.version, ident.region, ident.boot,
                  ident.elf_sha256))
        p.info("game pack %s, Vita profile %s" % (self.pack.name, o.vprofile))
        self.code_hash = self._code_hash()
        try:
            self.sdk, tried = tcm.detect(o.vitasdk)
        except tcm.ToolchainError as e:
            raise ConvertError("no_toolchain", str(e), "give --vitasdk DIR (a VitaSDK with arm-vita-eabi-gcc)")
        ver = self.sdk.version()
        p.info("VitaSDK %s, arm-vita-eabi-gcc %s" % (self.sdk.root, ver))
        if ver != tcm.WANT_GCC:
            p.warn("arm-vita-eabi-gcc %s, the pack was checked with %s: the program is built, its code differs from "
                   "the checked one" % (ver, tcm.WANT_GCC))
        self.md5cache = Md5Cache(os.path.join(self.work, "stage_md5.json"))
        self._step_end("identify", t0, False)
        if o.estimate_only:
            return self.result
        self._extract()
        self._analysis()
        if self._stop("analysis"):
            return self.result
        self._extras()                                     # the trap set is an input of levers lazy / mbsel
        if self._stop("extras"):
            return self.result
        self._translate_vita()
        if self._stop("translate"):
            return self.result
        self._modules_vita()
        self.vb = vbuild.VitaBuild(os.path.join(self.work, "build_vita"), self.pack.name, self.vp,
                                   os.path.join(VITA, "packs", self.pack.name), self.sdk, p, self.env,
                                   os.path.join(self.work, "logs", "build"), private=o.private, jobs=o.jobs)
        self.vb.link_cfg = self.vpack["link"]
        self.vb.debug_prefix_map = o.debug_prefix_map
        if o.pgo_generate:
            self.vb.pgo = ("generate",)
            p.warn("PGO training build: instrumented and slower; end each training run through the runtime's exit "
                   "(--max-seconds N in args.txt), then copy <data root>pgo.bin to this PC for --pgo-use")
        elif o.pgo_use:
            self.vb.pgo = ("use", [os.path.abspath(f) for f in o.pgo_use])
        os.makedirs(os.path.join(self.work, "logs", "build"), exist_ok=True)
        try:
            self._prepare_vita()
            if self._stop("prepare"):
                return self.result
            self._compile_vita()
            if self._stop("compile"):
                return self.result
            self._link_vita()
            eboot = self._self_vita()
            if self._stop("self"):
                return self.result
        except vbuild.BuildError as e:
            raise ConvertError(e.code, e.message, "see the log; a failure here is a bug of the converter or the pack",
                               log=e.log, tail=e.tail)
        vpk = self._vpk(eboot)
        if self._stop("vpk"):
            return self.result
        self._stage_vita()
        self._verify_vita(vpk)
        total = time.time() - t_all
        p.info("DONE in %.0f s: %s" % (total, self.folder_dir))
        self.result.update(folder=self.folder_dir, vpk=vpk, eboot=eboot, seconds=total)
        with open(os.path.join(self.work, "result.json"), "w") as f:
            json.dump(self.result, f, indent=1, default=str)
        return self.result

    def _stop(self, name):
        if self.o.stop_after == name:
            self.p.info("stopped after %s (--stop-after)" % name)
            return True
        return False

    # --- translate with the Vita profile's levers ---------------------------------------------------------------
    def _lists(self):
        return os.path.join(VITA, "packs", self.pack.name)

    def _vx(self, s):
        return s.replace("{lists}", self._lists()) if isinstance(s, str) else s

    def _translate_vita(self):
        args = ["--pack", self.pack.name, "--variant", self.vp["variant"], "--out", self.translation] + \
            [self._vx(a) for a in self.vp.get("translate", [])]
        lists = [sha_file(self._vx(a)) for a in self.vp.get("translate", []) if "{lists}" in a]
        # the translator's parallel emission passes its lever settings (LAZY_SKIP, MBSEL, LINL, FIDST, PLD, VCD) to
        # its workers only by fork: under spawn (Windows) the workers run with the defaults - measured 2026-12-15: a
        # 2-process run lost fidst and mbsel. Until the translator passes them, spawn platforms translate serially.
        spawn = os.name == "nt"
        fp = fingerprint("translate-vita", "serial" if spawn else "parallel", getattr(self, "fp_analysis", None),
                         self.code_hash,
                         [a for a in args if a != self.translation], lists, self._pack_inputs_hash())
        if self._cached("translate", fp):
            return
        t0 = time.time()
        if os.path.isdir(self.translation):
            shutil.rmtree(self.translation)
        env = dict(self.env)
        avail = tcm.avail_mb()
        nj = max(1, min(int(self.o.jobs), (avail // base.MB_PER_TRANSLATE_JOB) if avail else int(self.o.jobs)))
        if spawn:
            nj = 1
        env["PS2RC_TRANSLATE_JOBS"] = str(nj)
        self.p.log("translate: %d processes, variant %s" % (nj, self.vp["variant"]))
        run_logged([sys.executable, os.path.join(SRC, "ps2rc", "pipeline", "translate.py")] + args, self.repo, env,
                   os.path.join(self.work, "logs", "translate.log"), self.p, "translate")
        if not os.path.exists(os.path.join(self.translation, "stats.json")):
            raise ConvertError("translate", "the translation wrote no stats.json in %s" % self.translation)
        self._save("translate", fp, [self.translation], t0)

    # --- generators: the pack profile's + the VU0 micro code for lever vcd ---------------------------------------
    def _modules_vita(self):
        self.gens = self._modules()
        gen = next((g for g in (self._profile()[1].get("generators") or []) if g.get("name") == "vu0prog0"), None)
        if gen is None:
            raise ConvertError("pack", "pack %s has no vu0prog0 generator (lever vcd needs it)" % self.pack.name)
        a = gen["args"]
        self.vu0d_inc = os.path.join(self.work, "modules", "vu0d_micro.inc")
        elf = os.path.join(self.disc_dir, gen["input"])
        cmd = [sys.executable, "-m", "ps2rc.vu.micro_gen", "--elf", elf, "--chain", "0x%X" % a["chain"],
               "--entries", ",".join("0x%x" % e for e in a["entries"]), "--sym", "vu0d", "--mode", a["mode"],
               "--extern", "-o", self.vu0d_inc]
        run_logged(cmd, self.repo, self.env, os.path.join(self.work, "logs", "modules.log"), self.p,
                   "generator vu0d")
        self.p.log("modules: vu0d (lever vcd) -> %s" % self.vu0d_inc)

    # --- build -----------------------------------------------------------------------------------------------------
    def _tree_hash(self):
        return fingerprint(tree_hash(os.path.join(SRC, "hle")), tree_hash(os.path.join(SRC, "runtime")),
                           tree_hash(os.path.join(SRC, "audio")), tree_hash(os.path.join(SRC, "games", self.pack.name)),
                           tree_hash(VITA), tree_hash(os.path.join(SRC, "ps2rc")),
                           tree_hash(self.o.private) if self.o.private else None)

    def _prepare_vita(self):
        fp = fingerprint("prepare-vita", self.rec.path("translate"), tree_hash(os.path.join(self.translation,
                                                                                            "stats.json")),
                         self._tree_hash(), json.dumps(self.vp, sort_keys=True),
                         [tree_hash(g[0]) for g in self.gens], sha_file(self.vu0d_inc),
                         tree_hash(os.path.join(self.work, "phase6psp")))
        b = self.vb.b
        outs = [os.path.join(b, "gen"), os.path.join(b, "hle"), os.path.join(b, "rt")]
        if self._cached("prepare", fp):
            self.vb.sh, self.vb.prof = self.vb.pack_vars(os.path.join(self.work, "modules"))[1:]
            return
        t0 = time.time()
        os.makedirs(b, exist_ok=True)
        self.vb.prepare_gen(self.translation, os.path.join(self.work, "modules"), self.vu0d_inc)
        self.vb.hle_set(audio=bool(self.vpack["base"].get("audio", True)))
        self._save("prepare", fp, outs, t0)

    def _compile_vita(self):
        self._step_begin("compile")
        t0 = time.time()
        n, total = self.vb.compile()
        self.p.log("compile: %d of %d units compiled in %.0f s" % (n, total, time.time() - t0))
        self._step_end("compile", t0, n == 0)

    def _link_vita(self):
        self._step_begin("link")
        t0 = time.time()
        self.elf = self.vb.link()
        self._step_end("link", t0, False)

    def _self_vita(self):
        self._step_begin("self")
        t0 = time.time()
        eboot = self.vb.make_self()
        self.p.log("eboot.bin %d bytes, SHA-256 %s" % (os.path.getsize(eboot), _sha256(eboot)))
        self._step_end("self", t0, False)
        return eboot

    def _vpk(self, eboot):
        self._step_begin("vpk")
        t0 = time.time()
        app = dict(self.vpack["app"])
        if self.o.title:
            app["title"] = self.o.title
        os.makedirs(self.folder_dir, exist_ok=True)
        out = os.path.join(self.folder_dir, self.vpk_name)
        livearea = dict(self.o.livearea)
        if self.o.disc_art:
            livearea.update(self._disc_art_slots(livearea))
        try:
            members = package.build_vpk(self.sdk, eboot, app, livearea, out, os.path.join(self.work, "vpk"),
                                        os.path.join(self.work, "logs", "vpk.txt"))
        except package.PackageError as e:
            raise ConvertError("vpk", str(e), "check the LiveArea pictures / title")
        self.vpk_members = members
        self.p.log("vpk: %s, %d bytes, members %s" % (out, os.path.getsize(out), ", ".join(m for m, _s in members)))
        self._step_end("vpk", t0, False)
        return out

    def _disc_art_slots(self, given):
        """--disc-art: the slots the player left empty get the pack's suggested pictures of his own disc (read from
        the disc image into the work folder; nothing leaves this PC except inside his own package)"""
        from . import disc_art
        if not disc_art.available(self.vpack):
            self.p.emit("warn", "this game pack has no pictures to read from the disc; the converter's own art is used")
            return {}
        try:
            return disc_art.suggested_slots(self.o.source, self.vpack, os.path.join(self.work, "disc_art"),
                                            os.path.join(self.work, "livearea"), skip=set(given), log=self.p.log)
        except Exception as e:         # the converter's own art then; the package is still made
            self.p.emit("warn", "pictures from your disc not used: %s" % e)
            return {}

    # --- data folder -----------------------------------------------------------------------------------------------
    def _player(self):
        """(ps2rc.cfg text, extra args lines) from the template + the player's choices (release profiles)"""
        if not hasattr(self, "_player_cache"):
            lang = self.o.lang or "en"
            self._player_cache = vsettings.render(self.pack.name, self.vpack, self.o.settings, lang)
        return self._player_cache

    def _args_text(self):
        root = self.data_root
        kind = self.vp.get("args", "release")
        a = list(self.vpack["args"][kind])
        if kind != "dev":
            a += self._player()[1]
        return "# PS2RC-Vita runtime options (written by the converter %s, profile %s)\n%s\n" % (
            VERSION, self.o.vprofile, "\n".join(x.replace("{root}", root) for x in a))

    def _cfg_bytes(self):
        if self.vp.get("args") == "dev" and self.vpack["cfg"].get("dev_bytes"):
            return self.vpack["cfg"]["dev_bytes"]
        return self._player()[0].encode("utf-8")

    def _stage_vita(self):
        o = self.o
        # the Vita runtime reads the disc files as they are on the disc (no PSP heap replacements)
        self.recipe.replacements = lambda: {}
        st = Stager(self.disc, self.recipe, self.data_dir, self.p, self.md5cache)
        boot_name = self.pack.get("id.boot_elf") or os.path.basename(self.ident.boot)
        sel = st.selection(o.audio if o.audio != "none" else None, self.ident.boot) if o.stage_disc else []
        args, cfg = self._args_text().encode("ascii"), self._cfg_bytes()
        fp = fingerprint("stage-vita", os.path.normcase(self.data_dir), [(f.iso, f.size) for f in sel], hashlib.sha256(args + b"\0" + cfg).hexdigest(),
                         tree_hash(os.path.join(self.work, "iso_meta.bin")),
                         tree_hash(os.path.join(self.work, "discmap.txt")))
        if self._cached("stage", fp):
            return
        t0 = time.time()
        st.copy_file(os.path.join(self.disc_dir, boot_name), boot_name)
        st.copy_file(os.path.join(self.work, "discmap.txt"), "discmap.txt")
        st.copy_file(os.path.join(self.work, "iso_meta.bin"), "iso_meta.bin")
        st.write_bytes("args.txt", args)
        st.write_bytes("ps2rc.cfg", cfg)
        if o.stage_disc:
            files, total, lines = st.stage_disc(o.audio if o.audio != "none" else None, self.ident.boot)
            with open(os.path.join(self.folder_dir, "disc_files.txt"), "w", encoding="ascii", newline="\n") as f:
                f.write("# disc files staged under data/.../disc/ (path, size in bytes)\n" + "\n".join(lines) + "\n")
            self.p.log("stage: %d disc files, %.1f MB" % (len(files), total / 1e6))
        else:
            self.p.warn("stage: disc files NOT staged (--no-disc): the data folder holds only the boot program, "
                        "disc map and run options")
        self._save("stage", fp, [self.data_dir], t0)

    def _verify_vita(self, vpk):
        self._step_begin("verify")
        t0 = time.time()
        import zipfile
        with zipfile.ZipFile(vpk) as z:
            names = set(z.namelist())
        need = {"eboot.bin", "sce_sys/param.sfo", "sce_sys/icon0.png", "sce_sys/livearea/contents/bg.png",
                "sce_sys/livearea/contents/startup.png", "sce_sys/livearea/contents/template.xml"}
        if need - names:
            raise ConvertError("verify", "the VPK lacks %s" % ", ".join(sorted(need - names)))
        with open(os.path.join(self.folder_dir, "README_PS2RC-Vita.txt"), "w", encoding="utf-8", newline="\n") as f:
            f.write(README % (VERSION, self.vpk_name, self.o.title or self.vpack["app"]["title"]))
        n, total = manifest(self.folder_dir, self.p, self.md5cache)
        self.p.log("verify: VPK members OK; MANIFEST.md5 %d files, %.1f MB" % (n, total / 1e6))
        self._step_end("verify", t0, False)


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()
