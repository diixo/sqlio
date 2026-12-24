"""Check the sdist's contents (roadmap M5-8, .github/workflows/wheels.yml).

usage: check_sdist.py SDIST.tar.gz

The sdist holds what builds and tests the package (pyproject.toml,
sdist.exclude) and nothing else: the engine, the module, its tests and the
build files, not the engine's test suites and corpora, the benchmarks, the
docs, the repository's tooling or local files. Building and testing from
the sdist shows nothing needed is missing; this shows nothing else is in it.
"""

import re
import sys
import tarfile

ALLOWED = re.compile(
    r"(PKG-INFO|pyproject\.toml|CMakeLists\.txt|CMakePresets\.json|LICENSE|README\.md"
    r"|cmake/[^/]+\.cmake|include/sqlio/.+|src/.+|python/.+|tests/python/test_[a-z0-9_]+\.py)"
)
FORBIDDEN_PARTS = ("__pycache__",)
MAX_BYTES = 2 * 1024 * 1024  # 1.2 MB unpacked at M5-8; the corpora alone are megabytes


def main(argv):
    if len(argv) != 2:
        sys.exit(__doc__)
    problems = []
    with tarfile.open(argv[1]) as tar:
        members = [m for m in tar.getmembers() if m.isfile()]
    prefixes = {m.name.split("/", 1)[0] for m in members}
    if len(prefixes) != 1 or not re.fullmatch(r"sqlio-[0-9.]+", next(iter(prefixes))):
        problems.append(f"expected one top directory sqlio-<version>, found {sorted(prefixes)}")
    for m in members:
        path = m.name.split("/", 1)[1] if "/" in m.name else m.name
        if not ALLOWED.fullmatch(path) or any(p in path.split("/") for p in FORBIDDEN_PARTS):
            problems.append(f"not part of the package's source: {path}")
    for required in ("pyproject.toml", "CMakeLists.txt", "LICENSE", "README.md", "python/CMakeLists.txt",
                     "python/README.md"):  # the PyPI page
        if not any(m.name.endswith("/" + required) and m.name.count("/") == required.count("/") + 1
                   for m in members):
            problems.append(f"missing {required}")
    if not any("/tests/python/test_" in m.name for m in members):
        problems.append("missing the tests (tests/python)")
    size = sum(m.size for m in members)
    if size > MAX_BYTES:
        problems.append(f"{size} bytes unpacked, more than {MAX_BYTES}")
    if problems:
        sys.exit("\n".join(problems))
    print(f"ok: {len(members)} files, {size} bytes unpacked")


if __name__ == "__main__":
    main(sys.argv)
