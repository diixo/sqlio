"""The package sqlio installs and imports (roadmap M5-1)."""

import importlib.machinery
import importlib.metadata
import os
import pathlib
import re

import pytest

import sqlio
from sqlio import _sqlio


def project_version():
    text = (pathlib.Path(__file__).parents[2] / "CMakeLists.txt").read_text(encoding="utf-8")
    return re.search(r"project\(sqlio\s+VERSION\s+([0-9.]+)", text).group(1)


def test_the_version_is_the_engines_and_the_projects():
    assert sqlio.__version__ == sqlio.sqlio_version == _sqlio.libversion()
    assert sqlio.__version__ == project_version()
    assert importlib.metadata.version("sqlio") == sqlio.__version__  # the wheel's metadata


def test_the_source_id_names_the_engine_and_its_version():
    assert _sqlio.sourceid().startswith("sqlio " + sqlio.__version__)


def test_the_native_module_uses_the_stable_abi():
    # One module for every Python from 3.11: .abi3.so on Unix, .pyd on
    # Windows (where the stable ABI has no filename tag).
    path = pathlib.Path(_sqlio.__file__)
    if path.suffix == ".pyd":
        assert path.name == "_sqlio.pyd"
    else:
        assert path.name.endswith(".abi3.so"), path.name
    assert any(path.name.endswith(s) for s in importlib.machinery.EXTENSION_SUFFIXES)


def test_a_release_wheel_has_no_test_hooks():
    # The wheel workflow (M5-8) sets SQLIO_RELEASE_WHEEL: what it ships is
    # built without the engine's test points, so without _test_fail_syncs.
    if not os.environ.get("SQLIO_RELEASE_WHEEL"):
        pytest.skip("not testing a release wheel")
    assert not hasattr(_sqlio, "_test_fail_syncs")
    assert "site-packages" in pathlib.Path(_sqlio.__file__).parts  # the installed wheel, not a source tree
