#!/usr/bin/env python3
"""Builds the DeskSlate Android app on a Windows PC: what build_apk.sh does elsewhere, without bash.

    python scripts/build_apk_windows.py [--sign] [--part kernel|guest|java]

It needs the Android SDK (ANDROID_HOME) with an NDK, a JDK, CMake, Ninja and zig (or its Python package,
ziglang), and leaves build-apk/aligned.apk. With --sign it makes build-apk/DeskSlate.apk of that, with the key that
.keystore/release-signing.properties of the main checkout names. POCKETNT_APP_ID gives the app another name, POCKETNT_DEBUG=1 lets a debugger at it.
"""
import argparse
import concurrent.futures
import os
import pathlib
import re
import shutil
import subprocess
import sys
import zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT, KERNEL, GUEST = ROOT / "build-apk", ROOT / "build/android", ROOT / "build/guest"
SDK = pathlib.Path(os.environ.get("ANDROID_HOME") or pathlib.Path.home() / "AppData/Local/Android/Sdk")
ID = os.environ.get("POCKETNT_APP_ID", "com.jeiel85.deskslate")
NATIVE = ("pocketnt", "pntgpu", "pntsound", "pntsetup")
ASSETS = ("pntshell.exe", "pntd3d.dll", "pntaudio.dll", "pntd3d64.dll", "pntaudio64.dll", "pntd3d32.dll", "pntaudio32.dll",
          "pntsxs.dll", "pntsxs64.dll", "pntsxs32.dll")


def newest(folder, pattern):
    """The highest release of an SDK package; previews and names that are not versions do not count."""
    found = [(tuple(map(int, re.findall(r"\d+", p.name))), p) for p in folder.glob(pattern)
             if re.fullmatch(r"(android-)?\d+(\.\d+)*", p.name)]
    if not found:
        sys.exit(f"{folder} has nothing like {pattern}")
    return max(found)[1]


def run(*command):
    subprocess.run([str(c) for c in command], check=True, cwd=ROOT)


def ndk():
    return pathlib.Path(os.environ["ANDROID_NDK_HOME"]) if "ANDROID_NDK_HOME" in os.environ else newest(SDK / "ndk", "*")


def kernel():
    run("cmake", "-S", ROOT / "kernel", "-B", KERNEL, "-G", "Ninja", "--log-level=WARNING",
        f"-DCMAKE_TOOLCHAIN_FILE={(ndk() / 'build/cmake/android.toolchain.cmake').as_posix()}",
        "-DANDROID_ABI=arm64-v8a", "-DANDROID_PLATFORM=android-29", "-DCMAKE_BUILD_TYPE=Release")
    run("cmake", "--build", KERNEL)


def commands(script, values=None):
    """The zig commands of one of the shell scripts, so that their options are in one place."""
    text = (ROOT / "scripts" / script).read_text(encoding="utf-8").replace("\\\n", " ")
    for line in text.splitlines():
        if line.startswith("zig "):
            for name, value in (values or {}).items():
                line = line.replace("$" + name, value)
            parts = []
            for word in line.split()[1:]:
                parts += sorted(p.relative_to(ROOT).as_posix() for p in ROOT.glob(word)) if "*" in word else [word]
            yield parts


def guest():
    zig = [shutil.which("zig")] if shutil.which("zig") else [sys.executable, "-m", "ziglang"]
    GUEST.mkdir(parents=True, exist_ok=True)
    todo = list(commands("build_shell.sh"))
    for cpu, to in (("aarch64", ""), ("x86_64", "64"), ("x86", "32")):
        todo += commands("build_driver.sh", {"cpu": cpu, "to": to})
    if len(todo) != 13:
        sys.exit(f"{len(todo)} zig commands in the scripts, not 13: this script has to follow them")
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        list(pool.map(lambda c: run(*zig, *c), todo))


def java():
    tools, platform = newest(SDK / "build-tools", "*"), newest(SDK / "platforms", "android-*")
    jar = platform / "android.jar"
    if OUT.exists():
        shutil.rmtree(OUT)
    for d in ("res", "classes", "dex", "native"):
        (OUT / d).mkdir(parents=True)
    manifest = (ROOT / "app/AndroidManifest.xml").read_text(encoding="utf-8")
    (OUT / "AndroidManifest.xml").write_text(re.sub(r'com\.pocketnt\.app\.(files|documents)"', ID + r'.\1"', manifest), encoding="utf-8")
    run(tools / "aapt2.exe", "compile", "--dir", ROOT / "app/res", "-o", OUT / "res/compiled.zip")
    run(tools / "aapt2.exe", "link", "-o", OUT / "base.apk", "-I", jar, "--manifest", OUT / "AndroidManifest.xml",
        "--rename-manifest-package", ID, "--java", OUT / "gen",
        *(["--debug-mode"] if os.environ.get("POCKETNT_DEBUG") else []), OUT / "res/compiled.zip")
    sources = [p for d in (ROOT / "app/src", OUT / "gen") for p in d.rglob("*.java")]
    (OUT / "sources.txt").write_text("\n".join(f'"{p.as_posix()}"' for p in sources), encoding="utf-8")
    run("javac", "--release", "17", "-encoding", "UTF-8", "-nowarn", "-classpath", jar, "-d", OUT / "classes",
        f"@{OUT / 'sources.txt'}")
    with zipfile.ZipFile(OUT / "classes.jar", "w") as z:
        for p in (OUT / "classes").rglob("*.class"):
            z.write(p, p.relative_to(OUT / "classes").as_posix())
    run("java", "-cp", tools / "lib/d8.jar", "com.android.tools.r8.D8", "--release", "--min-api", "26", "--lib", jar,
        "--output", OUT / "dex", OUT / "classes.jar")
    versions = platform / "data/api-versions.xml"
    if versions.is_file():
        run(sys.executable, "-X", "utf8", ROOT / "scripts/check_api.py", tools / "dexdump.exe", versions, OUT / "dex/classes.dex")
    return tools


def package(tools):
    strip = next(ndk().glob("toolchains/llvm/prebuilt/*/bin/llvm-strip.exe"))
    with zipfile.ZipFile(OUT / "base.apk", "a", zipfile.ZIP_DEFLATED) as z:
        z.write(OUT / "dex/classes.dex", "classes.dex")
        for name in NATIVE:
            lib = OUT / "native" / f"lib{name}.so"
            shutil.copy(KERNEL / name, lib)
            run(strip, "--strip-debug", lib)  # the files in build/android keep what a debugger needs
            z.write(lib, f"lib/arm64-v8a/{lib.name}")
        for name in ASSETS:
            z.write(GUEST / name, f"assets/{name}")
    run(tools / "zipalign.exe", "-f", "-p", "4", OUT / "base.apk", OUT / "aligned.apk")
    print(f"[apk] {OUT / 'aligned.apk'}, {ID}, not signed yet")


def sign(tools):
    common = subprocess.run(["git", "rev-parse", "--path-format=absolute", "--git-common-dir"], cwd=ROOT, check=True,
                            capture_output=True, text=True).stdout.strip()
    folder = pathlib.Path(common).parent / ".keystore"
    lines = (folder / "release-signing.properties").read_text(encoding="utf-8").splitlines()
    key = dict(line.split("=", 1) for line in lines if "=" in line and not line.startswith("#"))
    apk = OUT / "DeskSlate.apk"
    jar = tools / "lib/apksigner.jar"
    subprocess.run(["java", "-jar", str(jar), "sign", "--ks", str(folder / key["storeFile"]), "--ks-key-alias", key["keyAlias"],
                    "--ks-pass", "env:DESKSLATE_KS_PASS", "--out", str(apk), str(OUT / "aligned.apk")], check=True,
                   env={**os.environ, "DESKSLATE_KS_PASS": key["storePassword"]})
    run("java", "-jar", jar, "verify", "--print-certs", apk)
    print(f"[apk] {apk}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--part", choices=("kernel", "guest", "java"), help="only this, and no app")
    parser.add_argument("--sign", action="store_true", help="sign the app with the key of the releases")
    args = parser.parse_args()
    part = args.part
    if part:
        {"kernel": kernel, "guest": guest, "java": java}[part]()
    else:
        kernel()
        guest()
        tools = java()
        package(tools)
        if args.sign:
            sign(tools)
