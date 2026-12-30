# SPDX-License-Identifier: BSD-3-Clause
"""
conftest.py - videocodec-library's suite (tests/README.md): emu68-common's
harness (emu68test, from the superbuild's prefix) and this repository's video
part of it (videocodectest/, which the build also installs for the codec
backends' suites).
"""
from __future__ import annotations

import sys
from pathlib import Path

import pytest

TESTS = Path(__file__).resolve().parent
sys.path.insert(0, str(TESTS))      # videocodectest, from this tree

pytest.register_assert_rewrite("emu68test", "videocodectest")    # before the first import: their asserts explain themselves

from emu68test import plugin  # noqa: E402
from videocodectest import suite  # noqa: E402

plugin.configure(suite.suite("videocodec-library", suite.COMPONENT, TESTS))
pytest_plugins = ["emu68test.plugin", "videocodectest.plugin"]


@pytest.fixture(scope="session")
def videocore_codecs(device) -> int:
    """How many rows videocore.codec has in the codec table: none on a machine without the VideoCore's codecs (a Pi 5)."""
    from videocodectest.tools import vctest
    r = vctest(device, "CODECS", 30)
    assert r.passed, r.kv.get("fail")
    return sum(1 for row in r.group("codec") if row.get("backend") == "videocore.codec")


@pytest.fixture(autouse=True)
def videocore_or_skip(request):
    """A test marked videocore is of the VideoCore's own codecs (H.264, MJPEG, the stills, the ISP, the encoders):
    skipped where videocore.codec lists none. The hardware is absent there, not a tool missing."""
    if request.node.get_closest_marker("videocore") is not None and not request.getfixturevalue("videocore_codecs"):
        pytest.skip("no VideoCore codecs on this machine (a Pi 5)")
