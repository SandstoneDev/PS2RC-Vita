"""Command line: python -m ps2rc_vita <disc.iso> --out DIR [options]

  --profile vita-release|vita-dev075b   Vita build profile (default vita-release)
  --private-inputs DIR                  developer inputs that are never shipped (profiles marked private)
  --vitasdk DIR                         the VitaSDK (default: app toolchain/vitasdk, VITASDK, C:/vitasdk)
  --work DIR                            work folder (default <out>/_ps2rc_vita_work; kept for fast re-runs)
  --title TEXT                          LiveArea title (default: the pack's neutral title)
  --icon0 / --bg / --startup / --pic0 PNG   LiveArea pictures (default: own art)
  --no-disc-art                         empty LiveArea slots keep the converter's own art (default: the pack's
                                        suggested pictures of your own disc, as in the window)
  --jobs N, --audio all|min|none, --no-disc, --stop-after STEP, --restart, --estimate
  --pgo-generate                        GCC profile-guided build, step 1: an instrumented (slower) training build that
                                        writes <data root>pgo.bin when a run ends through the runtime's own exit
  --pgo-use FILE                        step 2: build with the counts of that training run (repeat for several runs:
                                        merged with gcov-tool); same disc, profile and converter as the training build
"""
import argparse
import os
import sys

from . import VERSION, applog
from .pipeline import STEPS, Options, VitaConversion
from ps2rc.convert.steps import ConvertError, Progress


def main(argv=None):
    ap = argparse.ArgumentParser(prog="ps2rc_vita", description="PS2RC-Vita converter %s" % VERSION)
    ap.add_argument("source")
    ap.add_argument("--out", required=True)
    ap.add_argument("--work")
    ap.add_argument("--pack")
    ap.add_argument("--profile", dest="vprofile", default="vita-release")
    ap.add_argument("--private-inputs", dest="private")
    ap.add_argument("--vitasdk")
    ap.add_argument("--title")
    for s in ("icon0", "bg", "startup", "pic0"):
        ap.add_argument("--" + s)
    ap.add_argument("--no-disc-art", dest="disc_art", action="store_false",
                    help="empty LiveArea slots keep the converter's own art (default: the pack's suggested pictures "
                         "of your own disc)")
    ap.add_argument("--disc-art", dest="disc_art", action="store_true", help=argparse.SUPPRESS)   # the default
    ap.add_argument("--jobs", type=int)
    ap.add_argument("--audio", default="all", choices=("all", "min", "none"))
    ap.add_argument("--no-disc", dest="stage_disc", action="store_false")
    ap.add_argument("--stop-after", choices=[n for n, _t in STEPS])
    ap.add_argument("--restart", action="store_true")
    ap.add_argument("--estimate", dest="estimate_only", action="store_true")
    ap.add_argument("--folder")
    ap.add_argument("--debug-prefix-map", help=argparse.SUPPRESS)   # developer: DWARF build dir of another build
    ap.add_argument("--pgo-generate", action="store_true",
                    help="PGO step 1: instrumented training build (writes pgo.bin in the data root at exit)")
    ap.add_argument("--pgo-use", action="append", metavar="FILE",
                    help="PGO step 2: build with the counts of a training run's pgo.bin (repeat to merge runs)")
    ap.add_argument("--install", metavar="HOST[:PORT]",
                    help="after the conversion, send the data + app to the Vita over VitaShell FTP (default port 1337)")
    a = ap.parse_args(argv)
    applog.start("command line: %s" % " ".join(sys.argv[1:] if argv is None else argv))
    kw = {k: v for k, v in vars(a).items() if k not in ("source", "out", "icon0", "bg", "startup", "pic0", "install")}
    kw["livearea"] = {s: getattr(a, s) for s in ("icon0", "bg", "startup", "pic0") if getattr(a, s)}
    o = Options(a.source, a.out, **kw)
    p = Progress()

    def show(ev):
        if ev[0] == "step":
            print("[%d/%d] %s" % (ev[1], ev[2], ev[4]), flush=True)
        elif ev[0] == "done":
            print("      %s: %.1f s%s" % (ev[1], ev[2], " (kept)" if ev[3] else ""), flush=True)
        elif ev[0] in ("info", "warn"):
            print(("WARNING: " if ev[0] == "warn" else "") + ev[1], flush=True)
        elif ev[0] == "log" and not ev[1].startswith("  "):
            print("  " + ev[1], flush=True)
    p.listeners.append(show)
    p.listeners.append(applog.event)
    print("log file: %s" % applog.path(), flush=True)
    try:
        conv = VitaConversion(o, p)
        res = conv.run()
        applog.write("conversion done: %s" % (res.get("vpk") or getattr(conv, "folder_dir", "")))
        if a.install and res.get("vpk"):
            from . import ftp_install
            host, _, port = a.install.partition(":")
            r = ftp_install.install(host, int(port or 1337), conv.data_dir, conv.data_root, res["vpk"],
                                    conv.vpack["app"]["title_id"], os.path.join(conv.work, "install"), p,
                                    log=print)
            print("install: %s" % r.get("app"))
    except ConvertError as e:
        print("\n".join(e.lines()), file=sys.stderr)
        applog.error("conversion failed: %s" % "\n".join(e.lines()))
        return 2
    except Exception as e:
        applog.error("conversion failed", e)
        raise
    finally:
        p.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
