#!/usr/bin/env python3
"""Package a release build as a self-contained macrdp.app, plus .dmg and .zip.

    scripts/package.py [BUILD_DIR] [OUT_DIR]       (defaults: build/release, dist)
    CODESIGN_IDENTITY="Developer ID Application: …" scripts/package.py

Called by `./build.sh -package` after the release build. Steps:

1. Copy the release binary and Info.plist into OUT_DIR/macrdp.app, with LICENSE and
   the example config in Contents/Resources; each bundled library's licence notices
   go to Contents/Resources/licenses/<package>/.
2. Walk the binary's library dependencies recursively. Every library outside
   /usr/lib and /System (FreeRDP from deps/install; FFmpeg, OpenSSL and their codec
   libraries from Homebrew) is copied into Contents/Frameworks and relinked to it:
   install ids and references become @rpath/<name>, the executable's only rpath is
   @executable_path/../Frameworks. Nothing outside the bundle is loaded at run time.
3. Set LSMinimumSystemVersion to the newest minimum OS of everything bundled. The app
   cannot run below the oldest macOS its libraries were built for, whatever
   CMAKE_OSX_DEPLOYMENT_TARGET says.
4. Sign the libraries, then the app, through scripts/signing.sh: CODESIGN_IDENTITY if
   set (a Developer ID also gets the hardened runtime and a timestamp, as
   notarization requires), else the stable local identity, else ad-hoc.
5. Verify: strict signature check; no reference outside the bundle or the system;
   the app runs (--version) and dyld loads nothing from outside.
6. Write macrdp-<version>-<arch>.dmg and .zip to OUT_DIR.
"""
import os
import plistlib
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build/release"))
OUT = os.path.abspath(sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, "dist"))
DEV_ID = os.environ.get("CODESIGN_IDENTITY", "")  # a real (Apple-issued) identity
SIGN = os.path.join(ROOT, "scripts/signing.sh")
BUNDLE_ID = "com.macrdp.server"
# Where @rpath references resolve at build time (FreeRDP uses @rpath install names).
SEARCH = [os.path.join(ROOT, "deps/install/lib"), "/opt/homebrew/lib", "/usr/local/lib"]


def run(*cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"package: {' '.join(cmd)} failed:\n{r.stderr.strip()}")
    return r.stdout


def is_system(path):
    return path.startswith(("/usr/lib/", "/System/"))


def load_commands(path):
    return run("otool", "-l", path)


def rpaths(path):
    return re.findall(r"cmd LC_RPATH\n\s+cmdsize \d+\n\s+path (\S+)", load_commands(path))


def dylib_refs(path):
    """Libraries `path` links (not its own install id)."""
    lines = run("otool", "-L", path).splitlines()[1:]
    refs = [l.strip().split(" (")[0] for l in lines]
    own = run("otool", "-D", path).splitlines()[1:]
    return [r for r in refs if not (own and r == own[0].strip())]


def resolve(ref, loader, exe_dir):
    """Absolute real path of a dependency reference, or None for a system library."""
    if is_system(ref):
        return None
    loader_dir = os.path.dirname(loader)
    if ref.startswith("@rpath/"):
        name = ref[len("@rpath/"):]
        dirs = []
        for rp in rpaths(loader):
            dirs.append(rp.replace("@loader_path", loader_dir).replace("@executable_path", exe_dir))
        for d in dirs + SEARCH:
            p = os.path.join(d, name)
            if os.path.exists(p):
                return os.path.realpath(p)
        sys.exit(f"package: cannot resolve {ref} (needed by {loader})")
    if ref.startswith("@loader_path/"):
        return os.path.realpath(os.path.join(loader_dir, ref[len("@loader_path/"):]))
    if ref.startswith("@executable_path/"):
        return os.path.realpath(os.path.join(exe_dir, ref[len("@executable_path/"):]))
    if not os.path.exists(ref):
        sys.exit(f"package: {ref} (needed by {loader}) does not exist")
    return os.path.realpath(ref)


LICENSE_FILE = re.compile(r"^(LICEN[CS]E|COPYING|COPYRIGHT|NOTICE)", re.I)


def copy_licenses(lib_real, res_dir):
    """Ship the licence notices of a bundled library: Contents/Resources/licenses/<pkg>/.
    Homebrew keeps them in the keg root (Cellar/<pkg>/<version>/); FreeRDP's are in
    its source tree."""
    if lib_real.startswith(os.path.join(ROOT, "deps/")):
        pkg, src = "freerdp", next(
            (os.path.join(ROOT, "deps/src", d) for d in sorted(os.listdir(os.path.join(ROOT, "deps/src")))
             if d.startswith("FreeRDP-")), None)
    else:
        m = re.match(r"(.*/Cellar/([^/]+)/[^/]+)/", lib_real)
        pkg, src = (m.group(2), m.group(1)) if m else (None, None)
    if not pkg:
        sys.exit(f"package: no licence source known for {lib_real}")
    dst = os.path.join(res_dir, "licenses", pkg)
    if os.path.isdir(dst):
        return
    files = [f for f in os.listdir(src) if LICENSE_FILE.match(f) and os.path.isfile(os.path.join(src, f))]
    if not files:
        sys.exit(f"package: no licence file found for {pkg} in {src}")
    os.makedirs(dst)
    for f in files:
        shutil.copy2(os.path.join(src, f), dst)


def minos(path):
    m = re.findall(r"cmd LC_BUILD_VERSION\n(?:.*\n){2}\s+minos (\S+)", load_commands(path))
    return m[0] if m else "0"


def vkey(v):
    return tuple(int(x) for x in v.split("."))


def main():
    exe_src = os.path.join(BUILD, "macrdp")
    plist_src = os.path.join(BUILD, "Info.plist")
    for f in (exe_src, plist_src):
        if not os.path.exists(f):
            sys.exit(f"package: {f} missing — build the release first (./build.sh release)")
    version = run(exe_src, "--version").split()[-1]
    arch = run("lipo", "-archs", exe_src).strip().replace(" ", "+")

    app = os.path.join(OUT, "macrdp.app")
    macos = os.path.join(app, "Contents/MacOS")
    fw = os.path.join(app, "Contents/Frameworks")
    res = os.path.join(app, "Contents/Resources")
    shutil.rmtree(app, ignore_errors=True)
    for d in (macos, fw, res):
        os.makedirs(d)
    exe = os.path.join(macos, "macrdp")
    shutil.copy2(exe_src, exe)
    shutil.copy2(plist_src, os.path.join(app, "Contents/Info.plist"))
    shutil.copy2(os.path.join(ROOT, "LICENSE"), res)
    shutil.copy2(os.path.join(ROOT, "packaging/macrdp.conf.example"), res)
    shutil.copy2(os.path.join(ROOT, "packaging/macos/macrdp.icns"), res)
    print(f"==> macrdp {version} ({arch}) -> {app}")

    # 1. Dependency closure: real path -> bundled file name, and each Mach-O's
    #    references with what they resolve to (resolved against the ORIGINAL files,
    #    whose rpaths still point at the build tree).
    exe_dir = os.path.dirname(exe_src)
    names = {}  # realpath -> name in Frameworks
    refs_of = {}  # original path -> [(ref, realpath)]
    todo = [exe_src]
    while todo:
        cur = todo.pop()
        refs_of[cur] = []
        for ref in dylib_refs(cur):
            real = resolve(ref, cur, exe_dir)
            if real is None:
                continue
            refs_of[cur].append((ref, real))
            if real not in names:
                own = run("otool", "-D", real).splitlines()[1:]
                name = os.path.basename(own[0].strip() if own else real)
                if name in names.values():
                    sys.exit(f"package: two different libraries named {name}")
                names[real] = name
                todo.append(real)
    print(f"==> bundling {len(names)} libraries:")

    # 2. Copy and relink.
    def relink(target, original, is_exe):
        for ref, real in refs_of[original]:
            new = "@rpath/" + names[real]
            if ref != new:
                run("install_name_tool", "-change", ref, new, target)
        for rp in rpaths(target):
            run("install_name_tool", "-delete_rpath", rp, target)
        run("install_name_tool", "-add_rpath",
            "@executable_path/../Frameworks" if is_exe else "@loader_path", target)

    newest = minos(exe_src)
    for real, name in sorted(names.items(), key=lambda kv: kv[1]):
        dst = os.path.join(fw, name)
        shutil.copy2(real, dst)
        os.chmod(dst, 0o755)  # Homebrew installs libraries read-only
        run("install_name_tool", "-id", "@rpath/" + name, dst)
        relink(dst, real, False)
        m = minos(real)
        if vkey(m) > vkey(newest):
            newest = m
        copy_licenses(real, res)
        print(f"    {name:34s} minos {m:6s} {real}")
    relink(exe, exe_src, True)

    # 3. Minimum macOS = the newest requirement of anything inside.
    plist_path = os.path.join(app, "Contents/Info.plist")
    with open(plist_path, "rb") as f:
        plist = plistlib.load(f)
    plist["LSMinimumSystemVersion"] = newest
    with open(plist_path, "wb") as f:
        plistlib.dump(plist, f)
    print(f"==> LSMinimumSystemVersion {newest}")

    # 4. Sign: libraries first, then the app (which seals them).
    real_id = bool(DEV_ID)
    extra = ["--options", "runtime", "--timestamp"] if real_id else []
    for name in names.values():
        run(SIGN, "sign", os.path.join(fw, name), *extra)
    run(SIGN, "sign", app, *extra, "--identifier", BUNDLE_ID)
    print(f"==> signed: {run(SIGN, 'identity').strip()}")
    print("    " + run("codesign", "-d", "-r-", app).strip().splitlines()[-1])

    # 5. Verify.
    run("codesign", "--verify", "--deep", "--strict", app)
    for f in [exe] + [os.path.join(fw, n) for n in names.values()]:
        for ref in dylib_refs(f):
            if not (is_system(ref) or ref.startswith("@rpath/")):
                sys.exit(f"package: {f} still references {ref}")
    env = dict(os.environ, DYLD_PRINT_LIBRARIES="1")
    r = subprocess.run([exe, "--version"], capture_output=True, text=True, env=env)
    if r.returncode != 0:
        sys.exit(f"package: the packaged app does not run:\n{r.stderr}")
    loaded = re.findall(r"dyld\[\d+\]: <[^>]*> (\S+)", r.stderr)
    outside = [p for p in loaded if not (is_system(p) or p.startswith(app))]
    if outside:
        sys.exit("package: loaded from outside the bundle:\n  " + "\n  ".join(outside))
    if real_id and not loaded:
        pass  # hardened runtime ignores DYLD_PRINT_LIBRARIES; the reference check above holds
    print(f"==> verified: runs ({r.stdout.strip()}), "
          f"{len([p for p in loaded if p.startswith(app)])} images from the bundle, none from outside")

    # 6. Archives.
    base = os.path.join(OUT, f"macrdp-{version}-{arch}")
    for ext in (".zip", ".dmg"):
        if os.path.exists(base + ext):
            os.remove(base + ext)
    run("ditto", "-c", "-k", "--keepParent", app, base + ".zip")
    stage = os.path.join(OUT, ".dmg-stage")
    shutil.rmtree(stage, ignore_errors=True)
    os.makedirs(stage)
    run("ditto", app, os.path.join(stage, "macrdp.app"))
    os.symlink("/Applications", os.path.join(stage, "Applications"))
    shutil.copy2(os.path.join(ROOT, "LICENSE"), stage)
    run("hdiutil", "create", "-quiet", "-volname", f"macrdp {version}", "-srcfolder", stage,
        "-fs", "HFS+", "-format", "UDZO", "-ov", base + ".dmg")
    shutil.rmtree(stage)
    if real_id:
        run(SIGN, "sign", base + ".dmg", "--timestamp")
    for ext in (".dmg", ".zip"):
        print(f"==> {base + ext}  ({os.path.getsize(base + ext) // 1048576} MB)")


if __name__ == "__main__":
    main()
