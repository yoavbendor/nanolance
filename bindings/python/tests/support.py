"""Test helpers (not collected by pytest)."""

from __future__ import annotations

import importlib
import types

import pytest


def require_pylance() -> types.ModuleType:
    """Official Lance format SDK: ``pip install pylance`` → ``import lance``."""
    pytest.importorskip("lance")
    lance = importlib.import_module("lance")
    if not hasattr(lance, "dataset"):
        pytest.skip("Install the Lance format SDK: pip install pylance")
    return lance


def pylance_name(lance: types.ModuleType, name: str):
    """A class of pylance's wherever the installed release keeps it: ``lance.dataset`` up to pylance 12,
    ``lance._dataset.index`` from pylance 15 (which moved Index, IndexFile and VectorIndexReader there)."""
    for module in ("dataset", "_dataset.index"):
        try:
            found = getattr(importlib.import_module(f"{lance.__name__}.{module}"), name, None)
        except ImportError:
            continue
        if found is not None:
            return found
    raise AttributeError(f"pylance {getattr(lance, '__version__', '?')} has no {name}")
