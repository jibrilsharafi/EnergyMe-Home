# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jibril Sharafi

"""The web server drops every request header that RequestBudget::keepsHeader() does not list, so reading another one would find nothing."""

from __future__ import annotations

import re
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[2]


def test_every_header_the_firmware_reads_is_kept():
    budget = (SOURCE / "lib/request_budget/request_budget.h").read_text(encoding="utf-8")
    kept = {name.lower() for name in re.findall(r'"([^"]+)"', re.search(r"KEPT\[\] = \{(.*?)\}", budget)[1])}
    read = {
        name.lower()
        for folder in ("src", "include")
        for path in (SOURCE / folder).rglob("*.*")
        if path.suffix in (".cpp", ".h")
        for name in re.findall(r'request->(?:hasHeader|getHeader|header)\(\s*"([^"]+)"', path.read_text(encoding="utf-8"))
    }
    assert read == kept
