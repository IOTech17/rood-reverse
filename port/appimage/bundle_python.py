"""Copies the running Python (interpreter, the standard library without its
tests and unused parts, PyYAML) to OUT, for the editor's tools.

    python3 bundle_python.py OUT LICENSES
"""
import os
import re
import shutil
import subprocess
import sys
import sysconfig

import yaml

# Not used by the tools, or needing libraries of their own.
SKIP = {"test", "tests", "idlelib", "tkinter", "turtledemo", "lib2to3", "ensurepip", "venv", "distutils", "pydoc_data",
        "sqlite3", "curses", "dbm", "site-packages", "dist-packages", "__pycache__", "asyncio", "wsgiref", "xmlrpc", "unittest"}
SKIP_MODULES = re.compile(r"_(ssl|hashlib|sqlite3|curses|curses_panel|tkinter|ctypes|ctypes_test|gdbm|dbm|test\w*|xx\w*|crypt|uuid|"
                          r"zstd|lzma|bz2|asyncio)\.|(readline|nis|ossaudiodev|xx\w*)\.")
SYSTEM = re.compile(r"(linux-vdso|ld-linux|libc|libm|libdl|libpthread|librt|libutil)[.-]")  # of the player's system

out, licenses = sys.argv[1], sys.argv[2]
version = "python%d.%d" % sys.version_info[:2]
stdlib = sysconfig.get_path("stdlib")
lib = os.path.join(out, "lib", version)
os.makedirs(os.path.join(out, "bin"))
os.makedirs(os.path.join(out, "deps"))
binary = os.path.join(out, "bin", "python3")
shutil.copy(os.path.realpath(sys.executable), binary)


def ignore(folder, names):
    return [n for n in names if n in SKIP or n.startswith("config-") or (n.endswith(".so") and SKIP_MODULES.match(n))]


shutil.copytree(stdlib, lib, ignore=ignore)
shutil.copytree(os.path.dirname(yaml.__file__), os.path.join(lib, "yaml"),
                ignore=lambda d, names: [n for n in names if n == "__pycache__" or n.endswith(".so")])
# Debian finds system packages in /usr/lib/python3/dist-packages: not here.
for d, _, names in os.walk(out):
    for n in names:
        p = os.path.join(d, n)
        if n == "sitecustomize.py" or (os.path.islink(p) and not os.path.exists(p)):
            os.remove(p)

native = [binary] + [os.path.join(d, n) for d, _, names in os.walk(lib) for n in names if n.endswith(".so")]
copied = set()
for p in native:
    subprocess.run(["strip", "--strip-debug", p], check=False)
    for name, path in re.findall(r"^\s*(\S+) => (/\S+)", subprocess.run(["ldd", p], capture_output=True, text=True).stdout, re.M):
        if not SYSTEM.match(name) and name not in copied:
            shutil.copy(os.path.realpath(path), os.path.join(out, "deps", name))
            copied.add(name)
print("python: %s, libraries: %s" % (sys.version.split()[0], ", ".join(sorted(copied)) or "none"))

for package in [version, "libpython%d.%d-stdlib" % sys.version_info[:2], "python3-yaml", "zlib1g", "libexpat1", "libmpdec3"]:
    text = "/usr/share/doc/%s/copyright" % package
    if os.path.exists(text):
        shutil.copy(text, os.path.join(licenses, package + ".txt"))
