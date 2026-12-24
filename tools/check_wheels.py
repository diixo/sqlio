"""Check the wheels in a directory (roadmap M5-8, .github/workflows/wheels.yml).

usage: check_wheels.py DIR PLATFORM_TAG...

DIR must hold exactly one wheel for each PLATFORM_TAG given and no other:
sqlio, the version in CMakeLists.txt, cp311-abi3 (one wheel serves every
Python from 3.11, ADR-0004), and a platform tag set that includes the one
given (auditwheel may add older manylinux aliases). Each wheel must hold the
package and its native module, the Django backend (sqlio_django, pure
Python), its own dist-info, and nothing else but, in
a Windows wheel, the MSVC C++ runtime that delvewheel (cibuildwheel 4's
default repair there) must bundle: msvcp140.dll, which the module (/MD)
imports and CPython does not ship (it ships vcruntime140); GitHub's runners
have it installed, so only this check notices a wheel without it.
"""

import pathlib
import re
import sys
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[1]


def project_version():
    text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    return re.search(r"project\(sqlio\s+VERSION\s+([0-9.]+)", text).group(1)


def check_contents(wheel, version):
    names = zipfile.ZipFile(wheel).namelist()
    problems = []
    if "sqlio/__init__.py" not in names:
        problems.append("no sqlio/__init__.py")
    native = [n for n in names if re.fullmatch(r"sqlio/_sqlio(\.abi3\.so|\.pyd)", n)]
    if len(native) != 1:
        problems.append(f"expected one native module sqlio/_sqlio.abi3.so or .pyd, found {native}")
    windows = wheel.name.endswith("-win_amd64.whl")
    runtime = [n for n in names if re.fullmatch(r"sqlio\.libs/msvcp140-[0-9a-f]+\.dll", n)]
    if windows and len(runtime) != 1:
        problems.append(f"expected the bundled sqlio.libs/msvcp140-<hash>.dll, found {runtime}")
    if "sqlio_django/__init__.py" not in names:
        problems.append("no sqlio_django/__init__.py")
    allowed = ("sqlio/", "sqlio_django/", f"sqlio-{version}.dist-info/") + (("sqlio.libs/",) if windows else ())
    stray = [n for n in names
             if not n.startswith(allowed) or (n.startswith("sqlio.libs/") and n not in runtime + ["sqlio.libs/"])]
    if stray:
        problems.append(f"files outside the package: {stray}")
    return problems


def main(argv):
    if len(argv) < 3:
        sys.exit(__doc__)
    directory, expected = pathlib.Path(argv[1]), argv[2:]
    version = project_version()
    wheels = sorted(directory.glob("*.whl"))
    print(*wheels, sep="\n")
    problems = []
    if len(wheels) != len(expected):
        problems.append(f"expected {len(expected)} wheels, found {len(wheels)}")
    found = set()
    for wheel in wheels:
        m = re.fullmatch(r"sqlio-(?P<v>[^-]+)-cp311-abi3-(?P<p>[^-]+)\.whl", wheel.name)
        if not m:
            problems.append(f"{wheel.name}: not sqlio-<version>-cp311-abi3-<platform>.whl")
            continue
        if m["v"] != version:
            problems.append(f"{wheel.name}: version {m['v']}, CMakeLists.txt has {version}")
        tags = set(m["p"].split("."))
        matched = [t for t in expected if t in tags]
        if len(matched) != 1:
            problems.append(f"{wheel.name}: platform {m['p']} is not one of {expected}")
        found.update(matched)
        problems += [f"{wheel.name}: {p}" for p in check_contents(wheel, version)]
    missing = [t for t in expected if t not in found]
    if missing:
        problems.append(f"no wheel for {missing}")
    if problems:
        sys.exit("\n".join(problems))
    print(f"ok: {len(wheels)} cp311-abi3 wheels of sqlio {version}")


if __name__ == "__main__":
    main(sys.argv)
