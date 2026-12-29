# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jibril Sharafi

"""The library patch must apply exactly or stop the build, never leave the library half patched."""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from patch_libraries import patch_library  # noqa: E402

ORIGINAL = "one\ntwo\nthree\nfour\nfive\nsix\n"
PATCH = """\
--- a/first.cpp
+++ b/first.cpp
@@ -1,3 +1,4 @@
 one
-two
+TWO
+two and a half
 three
@@ -5,2 +6,3 @@
 five
+five and a half
 six
--- a/second.cpp
+++ b/second.cpp
@@ -6 +6 @@
-six
+SIX
"""
FIRST = "one\nTWO\ntwo and a half\nthree\nfour\nfive\nfive and a half\nsix\n"
SECOND = "one\ntwo\nthree\nfour\nfive\nSIX\n"


@pytest.fixture
def src(tmp_path):
    for name in ("first.cpp", "second.cpp"):
        (tmp_path / name).write_text(ORIGINAL)
    return tmp_path


def contents(src):
    return (src / "first.cpp").read_text(), (src / "second.cpp").read_text()


def test_applies_every_hunk(src):
    patch_library(PATCH, src)
    assert contents(src) == (FIRST, SECOND)


def test_a_second_build_changes_nothing(src):
    patch_library(PATCH, src)
    before = (src / "first.cpp").stat().st_mtime_ns
    patch_library(PATCH, src)
    assert contents(src) == (FIRST, SECOND)
    assert (src / "first.cpp").stat().st_mtime_ns == before


def test_a_changed_patch_replaces_the_old_one(src):
    patch_library(PATCH, src)
    patch_library(PATCH.replace("+TWO", "+2"), src)
    assert contents(src) == (FIRST.replace("TWO", "2"), SECOND)


@pytest.mark.parametrize("name", ["first.cpp", "second.cpp"])
def test_another_library_version_is_refused_and_left_alone(src, name):
    (src / name).write_text(ORIGINAL.replace("six", "6"))
    before = contents(src)
    with pytest.raises(ValueError, match=name):
        patch_library(PATCH, src)
    assert contents(src) == before
